// ============================================================================
//  fmp4.h —— 极简分片式 MP4（fragmented MP4）写入器
//
//  设计目标：录制过程中持续追加、随时断电，已完成的部分仍可正常播放。
//    * 文件开头写 ftyp + moov（moov 内含 mvex，索引前置）
//    * 之后每 N 帧视频写一个 moof + mdat（自包含 fragment）
//    * 每个 fragment 一次写入并 fsync，断电最多损失最后一个未写完的 fragment
//
//  视频：H.264（AVCC / 4 字节长度前缀 NAL），avcC 内嵌 SPS/PPS
//  音频：AAC-LC（裸 AAC 帧，AudioSpecificConfig 写入 esds）
//  两个轨道按 fragment 组织：一个 moof 内两个 traf，共用一个 mdat
//
//  无第三方依赖，Windows / Linux 均可编译（用于单元测试）
// ============================================================================
#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <string>

#ifdef _WIN32
#include <io.h>
#define FMP4_SYNC(f) _commit(_fileno(f))
#define FMP4_SEEK(f, off, wh) _fseeki64(f, off, wh)
#define FMP4_TELL(f) _ftelli64(f)
#else
#include <unistd.h>
#define FMP4_SYNC(f) fsync(fileno(f))
#define FMP4_SEEK(f, off, wh) fseeko(f, off, wh)
#define FMP4_TELL(f) ftello(f)
#endif

namespace fmp4 {

inline void put8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
inline void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)(v & 0xFF));
}
inline void put24(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)v);
}
inline void put32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24));
    b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8));
    b.push_back((uint8_t)v);
}
inline void put64(std::vector<uint8_t>& b, uint64_t v) {
    put32(b, (uint32_t)(v >> 32));
    put32(b, (uint32_t)v);
}
inline void putBytes(std::vector<uint8_t>& b, const void* p, size_t n) {
    if (n) b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n);
}
inline void patch32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off] = (uint8_t)(v >> 24);
    b[off + 1] = (uint8_t)(v >> 16);
    b[off + 2] = (uint8_t)(v >> 8);
    b[off + 3] = (uint8_t)v;
}

// 简易 box 写入器：构造时占位 size/type，析构（end）时回填长度
struct Box {
    std::vector<uint8_t>& b;
    size_t start;
    Box(std::vector<uint8_t>& buf, const char* type) : b(buf), start(buf.size()) {
        put32(b, 0);
        b.push_back((uint8_t)type[0]);
        b.push_back((uint8_t)type[1]);
        b.push_back((uint8_t)type[2]);
        b.push_back((uint8_t)type[3]);
    }
    void end() {
        uint32_t sz = (uint32_t)(b.size() - start);
        patch32(b, start, sz);
    }
};

struct FullBox {
    Box box;
    FullBox(std::vector<uint8_t>& b, const char* type, uint8_t ver = 0, uint32_t flags = 0)
        : box(b, type) {
        put8(b, ver);
        put24(b, flags);
    }
    void end() { box.end(); }
};

inline void matrix(std::vector<uint8_t>& b) {
    put32(b, 0x00010000); put32(b, 0); put32(b, 0);
    put32(b, 0); put32(b, 0x00010000); put32(b, 0);
    put32(b, 0); put32(b, 0); put32(b, 0x40000000);
}

} // namespace fmp4

class Fmp4Muxer {
public:
    Fmp4Muxer() = default;
    ~Fmp4Muxer() { Close(); }

    void SetFragmentFrames(int n) { fragFrames_ = n > 0 ? n : 1; }
    const std::string& LastError() const { return err_; }
    bool IsOpen() const { return f_ != nullptr; }

    // 打开文件并写入 ftyp+moov；必须已提供 SPS/PPS
    bool Open(const char* path, int w, int h, int fps, bool hasAudio) {
        Close();
        w_ = w; h_ = h; fps_ = fps > 0 ? fps : 25;
        hasAudio_ = hasAudio;
        vTimescale_ = (uint32_t)fps_ * 1000u;
        vFrameDur_ = 1000u;
        vFrames_ = 0;
        vTicks_ = 0;
        aTicks_ = 0;
        seq_ = 0;
        vq_.clear();
        aq_.clear();
        err_.clear();
        headerDone_ = false;

#ifdef _WIN32
        if (fopen_s(&f_, path, "wb") != 0) f_ = nullptr;
#else
        f_ = fopen(path, "wb");
#endif
        if (!f_) { err_ = "open file failed"; return false; }
        return true;
    }

    void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) {
        sps_.assign(sps, sps + sl);
        pps_.assign(pps, pps + pl);
    }
    bool HasParamSets() const { return !sps_.empty() && !pps_.empty(); }
    void SetAudioConfig(const uint8_t* asc, size_t n) {
        if (n >= 2 && n <= 8) asc_.assign(asc, asc + n);
    }

    // avcc：已转成 4 字节长度前缀的 H.264 访问单元
    bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t durTicks = 0) {
        if (!f_) { err_ = "not open"; return false; }
        VSample s;
        s.data.assign(avcc, avcc + len);
        s.sync = sync;
        s.dur = durTicks ? durTicks : vFrameDur_;
        vq_.push_back(std::move(s));
        if (!headerDone_ && !HasParamSets()) return true;   // 等 SPS/PPS 到位再写头
        if (!headerDone_ && !WriteHeader()) return false;
        if ((int)vq_.size() >= fragFrames_) return EmitFragment();
        return true;
    }

    // 只把缓冲刷到磁盘（分片本身已 fsync，这里兜底）
    bool Flush() {
        if (!f_) return true;
        bool ok = (fflush(f_) == 0);
        if (!FMP4_SYNC(f_)) ok = false;
        return ok;
    }

    bool AddAudio(const uint8_t* data, size_t len) {
        if (!f_ || !hasAudio_) return true;
        aq_.emplace_back(data, data + len);
        return true;
    }

    // 结束：把剩余数据写成最后一个（较短的）fragment
    bool Finish() {
        if (!f_) return true;
        bool ok = true;
        if (!vq_.empty()) ok = EmitFragment();
        PatchDurations();
        if (f_) {
            if (fflush(f_) != 0) ok = false;
            FMP4_SYNC(f_);
            fclose(f_);
            f_ = nullptr;
        }
        return ok;
    }

    void Close() {
        if (f_) { fclose(f_); f_ = nullptr; }
    }

    // 结束时把总时长回填到 mvhd/tkhd/mdhd（断电没走到这里的文件仍是合法的 0）
    void PatchDurations() {
        if (!f_ || mvhdDurOff_ < 0) return;
        const int64_t pos = FMP4_TELL(f_);
        const uint64_t vTotal = vTicks_ + PendingTicks();
        const uint64_t vMs = vTotal * 1000u / (uint64_t)vTimescale_;
        const uint64_t aMs = hasAudio_ ? aTicks_ * 1000u / (uint64_t)kAudioTimescale : 0;
        const uint64_t ms = vMs > aMs ? vMs : aMs;
        const uint32_t ms32 = ms > 0xFFFFFFFEull ? 0xFFFFFFFEu : (uint32_t)ms;
        PatchU32(mvhdDurOff_, ms32);
        if (tkhdDurOffV_ >= 0) PatchU32(tkhdDurOffV_, ms32);
        if (tkhdDurOffA_ >= 0) PatchU32(tkhdDurOffA_, ms32);
        if (mdhdDurOffV_ >= 0) PatchU32(mdhdDurOffV_, (uint32_t)vTotal);
        if (mdhdDurOffA_ >= 0) PatchU32(mdhdDurOffA_, (uint32_t)aTicks_);
        FMP4_SEEK(f_, pos, SEEK_SET);
        fflush(f_);
        FMP4_SYNC(f_);
    }

    void PatchU32(int64_t off, uint32_t v) {
        uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
        if (FMP4_SEEK(f_, off, SEEK_SET) != 0) return;
        fwrite(b, 1, 4, f_);
    }

    uint64_t BytesWritten() const { return written_; }

private:
    struct VSample { std::vector<uint8_t> data; bool sync = false; uint32_t dur = 0; };

    bool WriteAll(const void* p, size_t n) {
        if (n && fwrite(p, 1, n, f_) != n) { err_ = "write failed"; return false; }
        written_ += n;
        return true;
    }

    bool EmitFragment() {
        if (vq_.empty()) return true;

        int nv = (int)vq_.size();
        // 本 fragment 覆盖到的时间点（秒 → 音频 tick）
        uint64_t vEndTicks = vTicks_;
        for (int i = 0; i < nv; ++i) vEndTicks += vq_[i].dur;
        uint64_t aTarget = vEndTicks * (uint64_t)kAudioTimescale / vTimescale_;

        int na = 0;
        while (na < (int)aq_.size()) {
            uint64_t next = aTicks_ + (uint64_t)(na + 1) * kAacFrame;
            if (next > aTarget && na > 0) break;
            ++na;
            if (next >= aTarget) break;
        }
        if (na > (int)aq_.size()) na = (int)aq_.size();

        size_t vBytes = 0, aBytes = 0;
        for (int i = 0; i < nv; ++i) vBytes += vq_[i].data.size();
        for (int i = 0; i < na; ++i) aBytes += aq_[i].size();

        std::vector<uint8_t> moof;
        size_t offV = 0, offA = 0;

        {
            fmp4::Box moofBox(moof, "moof");
            {
                fmp4::FullBox mfhd(moof, "mfhd", 0, 0);
                fmp4::put32(moof, ++seq_);
                mfhd.end();
            }
            // ---- 视频 traf ----
            {
                fmp4::Box traf(moof, "traf");
                {
                    // tfhd: default-base-is-moof | default-sample-duration | default-sample-flags
                    fmp4::FullBox tfhd(moof, "tfhd", 0, 0x020000 | 0x000008 | 0x000020);
                    fmp4::put32(moof, 1);              // track_ID
                    fmp4::put32(moof, vFrameDur_);     // default_sample_duration
                    fmp4::put32(moof, 0x02000000);     // default_sample_flags (sync)
                    tfhd.end();
                }
                {
                    fmp4::FullBox tfdt(moof, "tfdt", 1, 0);
                    fmp4::put64(moof, vTicks_);
                    tfdt.end();
                }
                {
                    fmp4::FullBox trun(moof, "trun", 0, 0x000001 | 0x000100 | 0x000200 | 0x000400);
                    fmp4::put32(moof, (uint32_t)nv);
                    offV = moof.size();
                    fmp4::put32(moof, 0);              // data_offset 待回填
                    for (int i = 0; i < nv; ++i) {
                        fmp4::put32(moof, vq_[i].dur);
                        fmp4::put32(moof, (uint32_t)vq_[i].data.size());
                        fmp4::put32(moof, vq_[i].sync ? 0x02000000u : 0x01010000u);
                    }
                    trun.end();
                }
                traf.end();
            }
            // ---- 音频 traf ----
            if (hasAudio_ && na > 0) {
                fmp4::Box traf(moof, "traf");
                {
                    fmp4::FullBox tfhd(moof, "tfhd", 0, 0x020000 | 0x000008 | 0x000020);
                    fmp4::put32(moof, 2);
                    fmp4::put32(moof, (uint32_t)kAacFrame);
                    fmp4::put32(moof, 0x02000000);
                    tfhd.end();
                }
                {
                    fmp4::FullBox tfdt(moof, "tfdt", 1, 0);
                    fmp4::put64(moof, aTicks_);
                    tfdt.end();
                }
                {
                    fmp4::FullBox trun(moof, "trun", 0, 0x000001 | 0x000200);
                    fmp4::put32(moof, (uint32_t)na);
                    offA = moof.size();
                    fmp4::put32(moof, 0);
                    for (int i = 0; i < na; ++i)
                        fmp4::put32(moof, (uint32_t)aq_[i].size());
                    trun.end();
                }
                traf.end();
            }
            moofBox.end();
        }

        uint32_t dataOffV = (uint32_t)moof.size() + 8;
        uint32_t dataOffA = dataOffV + (uint32_t)vBytes;
        fmp4::patch32(moof, offV, dataOffV);
        if (offA) fmp4::patch32(moof, offA, dataOffA);

        // 两阶段提交：先把 mdat 数据写盘并 fsync，再回填 moof。
        // 断电视角：此刻文件尾部还没有 moof，解析器会把这段未提交区域当成
        // 填充/未知 box 跳过，已提交的分片完全不受影响 —— 也就是最多丢最后 1 秒。
        const int64_t moofLen = (int64_t)moof.size();
        const int64_t dataLen = 8 + (int64_t)vBytes + (int64_t)aBytes;

        if (FMP4_SEEK(f_, moofLen, SEEK_CUR) != 0) { err_ = "seek failed"; return false; }
        uint8_t mhdr[8];
        const uint32_t msz = (uint32_t)dataLen;
        mhdr[0] = (uint8_t)(msz >> 24); mhdr[1] = (uint8_t)(msz >> 16);
        mhdr[2] = (uint8_t)(msz >> 8);  mhdr[3] = (uint8_t)msz;
        mhdr[4] = 'm'; mhdr[5] = 'd'; mhdr[6] = 'a'; mhdr[7] = 't';
        if (!WriteAll(mhdr, 8)) return false;
        for (int i = 0; i < nv; ++i)
            if (!WriteAll(vq_[i].data.data(), vq_[i].data.size())) return false;
        for (int i = 0; i < na; ++i)
            if (!WriteAll(aq_[i].data(), aq_[i].size())) return false;
        if (fflush(f_) != 0) { err_ = "flush failed"; return false; }
        FMP4_SYNC(f_);

        const int64_t dataEnd = FMP4_TELL(f_);
        if (dataEnd < 0) { err_ = "tell failed"; return false; }
        const int64_t moofPos = dataEnd - dataLen - moofLen;
        if (FMP4_SEEK(f_, moofPos, SEEK_SET) != 0) { err_ = "seek failed"; return false; }
        if (!WriteAll(moof.data(), moof.size())) return false;
        if (fflush(f_) != 0) { err_ = "flush failed"; return false; }
        FMP4_SYNC(f_);
        if (FMP4_SEEK(f_, 0, SEEK_END) != 0) { err_ = "seek failed"; return false; }

        vTicks_ += vEndTicks - vTicks_;
        vFrames_ += nv;
        aTicks_ += (uint64_t)na * kAacFrame;
        vq_.clear();
        aq_.erase(aq_.begin(), aq_.begin() + na);
        return true;
    }

    bool WriteHeader() {
        std::vector<uint8_t> h;
        // ---- ftyp ----
        {
            fmp4::Box b(h, "ftyp");
            h.push_back('i'); h.push_back('s'); h.push_back('o'); h.push_back('m');
            fmp4::put32(h, 0x200);
            const char* brands[] = {"isom", "iso2", "avc1", "mp41"};
            for (auto s : brands) fmp4::putBytes(h, s, 4);
            b.end();
        }
        // ---- moov ----
        {
            fmp4::Box moov(h, "moov");
            {
                fmp4::FullBox mvhd(h, "mvhd", 0, 0);
                fmp4::put32(h, 0); fmp4::put32(h, 0);   // creation / modification
                fmp4::put32(h, 1000);                   // timescale
                mvhdDurOff_ = (int64_t)h.size();
                fmp4::put32(h, 0);                      // duration（结束时回填）
                fmp4::put32(h, 0x00010000);             // rate
                fmp4::put16(h, 0x0100);                 // volume
                fmp4::put16(h, 0);
                fmp4::put32(h, 0); fmp4::put32(h, 0);
                fmp4::matrix(h);
                for (int i = 0; i < 6; ++i) fmp4::put32(h, 0);
                fmp4::put32(h, 3);                      // next_track_ID
                mvhd.end();
            }
            // ---- 视频轨 ----
            {
                fmp4::Box trak(h, "trak");
                {
                    fmp4::FullBox tkhd(h, "tkhd", 0, 7);
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put32(h, 1);                  // track_ID
                    fmp4::put32(h, 0);
                    tkhdDurOffV_ = (int64_t)h.size();
                    fmp4::put32(h, 0);                  // duration（结束时回填）
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put16(h, 0);                  // layer
                    fmp4::put16(h, 0);                  // alternate_group
                    fmp4::put16(h, 0);                  // volume（视频为 0）
                    fmp4::put16(h, 0);
                    fmp4::matrix(h);
                    fmp4::put32(h, (uint32_t)w_ << 16);
                    fmp4::put32(h, (uint32_t)h_ << 16);
                    tkhd.end();
                }
                fmp4::Box mdia(h, "mdia");
                {
                    fmp4::FullBox mdhd(h, "mdhd", 0, 0);
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put32(h, vTimescale_);
                    mdhdDurOffV_ = (int64_t)h.size();
                    fmp4::put32(h, 0);
                    fmp4::put16(h, 0x55C4);             // 'und'
                    fmp4::put16(h, 0);
                    mdhd.end();
                }
                {
                    fmp4::FullBox hdlr(h, "hdlr", 0, 0);
                    fmp4::put32(h, 0);
                    fmp4::putBytes(h, "vide", 4);
                    fmp4::put32(h, 0); fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::putBytes(h, "VideoHandler", 13);
                    hdlr.end();
                }
                fmp4::Box minf(h, "minf");
                {
                    fmp4::FullBox vmhd(h, "vmhd", 0, 1);
                    fmp4::put16(h, 0);
                    fmp4::put16(h, 0); fmp4::put16(h, 0); fmp4::put16(h, 0);
                    vmhd.end();
                }
                {
                    fmp4::Box dinf(h, "dinf");
                    fmp4::FullBox dref(h, "dref", 0, 0);
                    fmp4::put32(h, 1);
                    {
                        fmp4::FullBox url(h, "url ", 0, 1);
                        url.end();
                    }
                    dref.end();
                    dinf.end();
                }
                {
                    fmp4::Box stbl(h, "stbl");
                    {
                        fmp4::FullBox stsd(h, "stsd", 0, 0);
                        fmp4::put32(h, 1);
                        {
                            fmp4::Box avc1(h, "avc1");
                            for (int i = 0; i < 6; ++i) fmp4::put8(h, 0);
                            fmp4::put16(h, 1);          // data_reference_index
                            fmp4::put16(h, 0); fmp4::put16(h, 0);
                            fmp4::put32(h, 0); fmp4::put32(h, 0); fmp4::put32(h, 0);
                            fmp4::put16(h, (uint16_t)w_);
                            fmp4::put16(h, (uint16_t)h_);
                            fmp4::put32(h, 0x00480000); // 72dpi
                            fmp4::put32(h, 0x00480000);
                            fmp4::put32(h, 0);
                            fmp4::put16(h, 1);          // frame_count
                            for (int i = 0; i < 32; ++i) fmp4::put8(h, 0);  // compressorname
                            fmp4::put16(h, 0x0018);     // depth
                            fmp4::put16(h, 0xFFFF);     // pre_defined
                            {
                                fmp4::Box avcC(h, "avcC");
                                fmp4::put8(h, 1);
                                fmp4::put8(h, sps_.size() > 1 ? sps_[1] : 0x42);
                                fmp4::put8(h, sps_.size() > 2 ? sps_[2] : 0x00);
                                fmp4::put8(h, sps_.size() > 3 ? sps_[3] : 0x1F);
                                fmp4::put8(h, 0xFF);        // 4 字节长度前缀
                                fmp4::put8(h, 0xE1);        // 1 个 SPS
                                fmp4::put16(h, (uint16_t)sps_.size());
                                fmp4::putBytes(h, sps_.data(), sps_.size());
                                fmp4::put8(h, 1);           // 1 个 PPS
                                fmp4::put16(h, (uint16_t)pps_.size());
                                fmp4::putBytes(h, pps_.data(), pps_.size());
                                avcC.end();
                            }
                            avc1.end();
                        }
                        stsd.end();
                    }
                    {
                        fmp4::FullBox stts(h, "stts", 0, 0);
                        fmp4::put32(h, 0);
                        stts.end();
                    }
                    {
                        fmp4::FullBox stsc(h, "stsc", 0, 0);
                        fmp4::put32(h, 0);
                        stsc.end();
                    }
                    {
                        fmp4::FullBox stsz(h, "stsz", 0, 0);
                        fmp4::put32(h, 0);
                        fmp4::put32(h, 0);
                        stsz.end();
                    }
                    {
                        fmp4::FullBox stco(h, "stco", 0, 0);
                        fmp4::put32(h, 0);
                        stco.end();
                    }
                    stbl.end();
                }
                minf.end();
                mdia.end();
                trak.end();
            }
            // ---- 音频轨 ----
            if (hasAudio_) {
                fmp4::Box trak(h, "trak");
                {
                    fmp4::FullBox tkhd(h, "tkhd", 0, 7);
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put32(h, 2);
                    fmp4::put32(h, 0);
                    tkhdDurOffA_ = (int64_t)h.size();
                    fmp4::put32(h, 0);
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put16(h, 0);
                    fmp4::put16(h, 0);
                    fmp4::put16(h, 0x0100);         // 音量
                    fmp4::put16(h, 0);
                    fmp4::matrix(h);
                    fmp4::put32(h, 0);
                    fmp4::put32(h, 0);
                    tkhd.end();
                }
                fmp4::Box mdia(h, "mdia");
                {
                    fmp4::FullBox mdhd(h, "mdhd", 0, 0);
                    fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::put32(h, kAudioTimescale);
                    mdhdDurOffA_ = (int64_t)h.size();
                    fmp4::put32(h, 0);
                    fmp4::put16(h, 0x55C4);
                    fmp4::put16(h, 0);
                    mdhd.end();
                }
                {
                    fmp4::FullBox hdlr(h, "hdlr", 0, 0);
                    fmp4::put32(h, 0);
                    fmp4::putBytes(h, "soun", 4);
                    fmp4::put32(h, 0); fmp4::put32(h, 0); fmp4::put32(h, 0);
                    fmp4::putBytes(h, "SoundHandler", 13);
                    hdlr.end();
                }
                fmp4::Box minf(h, "minf");
                {
                    fmp4::FullBox smhd(h, "smhd", 0, 0);
                    fmp4::put16(h, 0);
                    fmp4::put16(h, 0);
                    smhd.end();
                }
                {
                    fmp4::Box dinf(h, "dinf");
                    fmp4::FullBox dref(h, "dref", 0, 0);
                    fmp4::put32(h, 1);
                    {
                        fmp4::FullBox url(h, "url ", 0, 1);
                        url.end();
                    }
                    dref.end();
                    dinf.end();
                }
                {
                    fmp4::Box stbl(h, "stbl");
                    {
                        fmp4::FullBox stsd(h, "stsd", 0, 0);
                        fmp4::put32(h, 1);
                        {
                            fmp4::Box mp4a(h, "mp4a");
                            for (int i = 0; i < 6; ++i) fmp4::put8(h, 0);
                            fmp4::put16(h, 1);
                            fmp4::put32(h, 0); fmp4::put32(h, 0);
                            fmp4::put16(h, 2);          // channelcount
                            fmp4::put16(h, 16);         // samplesize
                            fmp4::put16(h, 0);          // pre_defined
                            fmp4::put16(h, 0);          // reserved
                            fmp4::put32(h, (uint32_t)kAudioTimescale << 16);
                            {
                                fmp4::FullBox esds(h, "esds", 0, 0);
                                uint8_t asc[2] = {0x11, 0x90};
                                if (asc_.size() == 2) { asc[0] = asc_[0]; asc[1] = asc_[1]; }
                                const uint8_t ascLen = 2;
                                // ES_Descriptor
                                fmp4::put8(h, 0x03);
                                fmp4::put8(h, (uint8_t)(3 + (15 + 2 + ascLen) + 3));
                                fmp4::put16(h, 1);          // ES_ID
                                fmp4::put8(h, 0);           // flags
                                // DecoderConfigDescriptor
                                fmp4::put8(h, 0x04);
                                fmp4::put8(h, (uint8_t)(15 + 2 + ascLen));
                                fmp4::put8(h, 0x40);        // MPEG-4 Audio
                                fmp4::put8(h, 0x15);        // 音频流
                                fmp4::put24(h, 0);          // bufferSizeDB
                                fmp4::put32(h, 192000);     // maxBitrate
                                fmp4::put32(h, 192000);     // avgBitrate
                                // DecoderSpecificInfo
                                fmp4::put8(h, 0x05);
                                fmp4::put8(h, ascLen);
                                fmp4::putBytes(h, asc, ascLen);
                                // SLConfigDescriptor
                                fmp4::put8(h, 0x06);
                                fmp4::put8(h, 1);
                                fmp4::put8(h, 0x02);
                                esds.end();
                            }
                            mp4a.end();
                        }
                        stsd.end();
                    }
                    {
                        fmp4::FullBox stts(h, "stts", 0, 0);
                        fmp4::put32(h, 0);
                        stts.end();
                    }
                    {
                        fmp4::FullBox stsc(h, "stsc", 0, 0);
                        fmp4::put32(h, 0);
                        stsc.end();
                    }
                    {
                        fmp4::FullBox stsz(h, "stsz", 0, 0);
                        fmp4::put32(h, 0);
                        fmp4::put32(h, 0);
                        stsz.end();
                    }
                    {
                        fmp4::FullBox stco(h, "stco", 0, 0);
                        fmp4::put32(h, 0);
                        stco.end();
                    }
                    stbl.end();
                }
                minf.end();
                mdia.end();
                trak.end();
            }
            // ---- mvex ----
            {
                fmp4::Box mvex(h, "mvex");
                {
                    fmp4::FullBox trex(h, "trex", 0, 0);
                    fmp4::put32(h, 1);
                    fmp4::put32(h, 1);
                    fmp4::put32(h, vFrameDur_);
                    fmp4::put32(h, 0);
                    fmp4::put32(h, 0);
                    trex.end();
                }
                if (hasAudio_) {
                    fmp4::FullBox trex(h, "trex", 0, 0);
                    fmp4::put32(h, 2);
                    fmp4::put32(h, 1);
                    fmp4::put32(h, (uint32_t)kAacFrame);
                    fmp4::put32(h, 0);
                    fmp4::put32(h, 0);
                    trex.end();
                }
                mvex.end();
            }
            moov.end();
        }

        if (!WriteAll(h.data(), h.size())) return false;
        if (fflush(f_) != 0) { err_ = "flush failed"; return false; }
        FMP4_SYNC(f_);
        headerDone_ = true;
        return true;
    }

    static const uint32_t kAudioTimescale = 48000;
    static const uint32_t kAacFrame = 1024;

    FILE* f_ = nullptr;
    int w_ = 0, h_ = 0, fps_ = 25;
    bool hasAudio_ = false;
    bool headerDone_ = false;
    int64_t mvhdDurOff_ = -1;
    int64_t tkhdDurOffV_ = -1, tkhdDurOffA_ = -1;
    int64_t mdhdDurOffV_ = -1, mdhdDurOffA_ = -1;
    int fragFrames_ = 40;
    uint32_t vTimescale_ = 25000;
    uint32_t vFrameDur_ = 1000;
    uint64_t vFrames_ = 0;
    uint64_t vTicks_ = 0;

    uint64_t PendingTicks() const {
        uint64_t t = 0;
        for (auto& s : vq_) t += s.dur;
        return t;
    }
    uint64_t aTicks_ = 0;
    uint32_t seq_ = 0;
    uint64_t written_ = 0;
    std::vector<uint8_t> sps_, pps_, asc_;
    std::vector<VSample> vq_;
    std::vector<std::vector<uint8_t>> aq_;
    std::string err_;
};
