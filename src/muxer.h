// ============================================================================
//  muxer.h —— 录制容器统一接口 + 多种封装格式
//
//  与直播伴侣的"录制格式"对应：
//    mp4(分片)  每 1 秒一个 fragment，断电安全（默认）
//    mp4        标准 MP4，索引 moov 在文件末尾
//    mov        QuickTime 封装（同标准 MP4）
//    mkv        Matroska，流式写入，断电也不会坏
//    flv        Flash Video，流式写入
//
//  输入统一：H.264（4 字节长度前缀 AVCC）+ AAC（裸帧，无 ADTS）
// ============================================================================
#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <vector>
#include <string>

#include "fmp4.h"

enum class MuxFormat { MP4Frag = 0, MP4 = 1, MOV = 2, MKV = 3, FLV = 4 };

struct MuxParams {
    std::string path;
    int w = 0, h = 0, fps = 0;
    bool hasAudio = false;
    MuxFormat format = MuxFormat::MP4Frag;
};

class IMuxWriter {
public:
    virtual ~IMuxWriter() {}
    virtual bool Open(const MuxParams& p) = 0;
    virtual void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) = 0;
    virtual bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t dur100ns = 0) = 0;
    virtual bool AddAudio(const uint8_t* aac, size_t len) = 0;
    virtual bool Flush() = 0;
    virtual bool Finish() = 0;
    virtual const std::string& Error() const = 0;
};

// ---------------------------------------------------------------- 公共工具
namespace mux {

struct SampleRef {
    int64_t off = 0;
    uint32_t size = 0;
    bool sync = false;
    uint32_t dur = 0;      // 100ns，0 表示按帧率均分
};

inline bool WriteAll(FILE* f, const void* p, size_t n) {
    return n == 0 || fwrite(p, 1, n, f) == n;
}
inline void Be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24)); b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8));  b.push_back((uint8_t)v);
}
inline void Be16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
inline void Be64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; --i) b.push_back((uint8_t)(v >> (8 * i)));
}

inline std::vector<uint8_t> AvcC(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) {
    std::vector<uint8_t> c;
    c.push_back(1);
    c.push_back(sps.size() > 1 ? sps[1] : 0x42);
    c.push_back(sps.size() > 2 ? sps[2] : 0x00);
    c.push_back(sps.size() > 3 ? sps[3] : 0x1E);
    c.push_back(0xFF); c.push_back(0xE1);
    Be16(c, (uint16_t)sps.size());
    c.insert(c.end(), sps.begin(), sps.end());
    c.push_back(1);
    Be16(c, (uint16_t)pps.size());
    c.insert(c.end(), pps.begin(), pps.end());
    return c;
}

inline std::vector<uint8_t> Esds(const uint8_t* asc, size_t ascLen) {
    std::vector<uint8_t> b;
    b.push_back(0x03);
    b.push_back((uint8_t)(3 + (15 + (int)ascLen) + 3));
    Be16(b, 1);
    b.push_back(0);
    b.push_back(0x04);
    b.push_back((uint8_t)(15 + (int)ascLen));
    b.push_back(0x40);
    b.push_back(0x15);
    b.push_back(0); b.push_back(0); b.push_back(0);
    Be32(b, 192000);
    Be32(b, 192000);
    b.push_back(0x05);
    b.push_back((uint8_t)ascLen);
    for (size_t i = 0; i < ascLen; ++i) b.push_back(asc[i]);
    b.push_back(0x06); b.push_back(0x01); b.push_back(0x02);
    return b;
}

inline void Matrix(std::vector<uint8_t>& b) {
    Be32(b, 0x00010000); Be32(b, 0); Be32(b, 0);
    Be32(b, 0); Be32(b, 0x00010000); Be32(b, 0);
    Be32(b, 0); Be32(b, 0); Be32(b, 0x40000000);
}

inline void Box(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& body) {
    Be32(out, (uint32_t)(8 + body.size()));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), body.begin(), body.end());
}
inline void FullBox(std::vector<uint8_t>& out, const char* type, uint8_t ver, uint32_t flags,
                    const std::vector<uint8_t>& body) {
    std::vector<uint8_t> b;
    b.push_back(ver);
    b.push_back((uint8_t)(flags >> 16)); b.push_back((uint8_t)(flags >> 8)); b.push_back((uint8_t)flags);
    b.insert(b.end(), body.begin(), body.end());
    Box(out, type, b);
}

inline int64_t Tell(FILE* f) { return (int64_t)FMP4_TELL(f); }
inline void Sync(FILE* f) { FMP4_SYNC(f); }

}  // namespace mux

// ============================================================================
//  标准 MP4 / MOV
// ============================================================================
class Mp4StdWriter : public IMuxWriter {
public:
    ~Mp4StdWriter() override { Close(); }
    const std::string& Error() const override { return err_; }

    bool Open(const MuxParams& p) override {
        Close();
        p_ = p;
        err_.clear();
#ifdef _WIN32
        if (fopen_s(&f_, p.path.c_str(), "wb") != 0) f_ = nullptr;
#else
        f_ = fopen(p.path.c_str(), "wb");
#endif
        if (!f_) { err_ = "open failed"; return false; }

        std::vector<uint8_t> h;
        {
            std::vector<uint8_t> body;
            const char* brand = (p.format == MuxFormat::MOV) ? "qt  " : "isom";
            body.insert(body.end(), brand, brand + 4);
            mux::Be32(body, 0x200);
            const char* comp[] = {"isom", "iso2", "avc1", "mp41"};
            for (auto s : comp) body.insert(body.end(), s, s + 4);
            mux::Box(h, "ftyp", body);
        }
        mdatPos_ = (int64_t)h.size();
        mux::Be32(h, 1);
        h.insert(h.end(), {'m', 'd', 'a', 't'});
        mux::Be64(h, 0);
        if (!mux::WriteAll(f_, h.data(), h.size())) { err_ = "write failed"; return false; }
        dataStart_ = (int64_t)h.size();
        return true;
    }

    void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) override {
        sps_.assign(sps, sps + sl);
        pps_.assign(pps, pps + pl);
    }

    bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t dur100ns = 0) override {
        if (!f_) { err_ = "not open"; return false; }
        mux::SampleRef s;
        s.off = mux::Tell(f_);
        s.size = (uint32_t)len;
        s.sync = sync;
        s.dur = dur100ns;
        if (!mux::WriteAll(f_, avcc, len)) { err_ = "write failed"; return false; }
        v_.push_back(s);
        return true;
    }

    bool AddAudio(const uint8_t* aac, size_t len) override {
        if (!f_ || !p_.hasAudio) return true;
        mux::SampleRef s;
        s.off = mux::Tell(f_);
        s.size = (uint32_t)len;
        s.sync = true;
        if (!mux::WriteAll(f_, aac, len)) { err_ = "write failed"; return false; }
        a_.push_back(s);
        return true;
    }

    bool Flush() override {
        if (!f_) return true;
        return fflush(f_) == 0;
    }

    bool Finish() override {
        if (!f_) return true;
        const int64_t end = mux::Tell(f_);
        WriteMoov();
        const uint64_t largesize = (uint64_t)(end - mdatPos_);
        if (FMP4_SEEK(f_, mdatPos_ + 8, SEEK_SET) == 0) {
            std::vector<uint8_t> sz;
            mux::Be64(sz, largesize);
            mux::WriteAll(f_, sz.data(), sz.size());
        }
        FMP4_SEEK(f_, 0, SEEK_END);
        fflush(f_);
        mux::Sync(f_);
        Close();
        return err_.empty();
    }

private:
    void Close() {
        if (f_) { fclose(f_); f_ = nullptr; }
        v_.clear(); a_.clear();
    }

    void ChunkOffsets(std::vector<uint8_t>& stbl, const std::vector<mux::SampleRef>& list) {
        std::vector<uint8_t> b;
        mux::Be32(b, (uint32_t)list.size());
        for (auto& s : list) mux::Be32(b, (uint32_t)s.off);
        mux::FullBox(stbl, "stco", 0, 0, b);
    }

    void WriteMoov() {
        const uint32_t vScale = (uint32_t)(p_.fps > 0 ? p_.fps : 25) * 1000u;
        auto vTicksAt = [&](size_t i) -> uint32_t {
            if (i < v_.size() && v_[i].dur) {
                uint32_t t = (uint32_t)((uint64_t)v_[i].dur * vScale / 10000000ull);
                return t ? t : 1;
            }
            return 1000u;
        };
        uint64_t totalV = 0;
        for (size_t i = 0; i < v_.size(); ++i) totalV += vTicksAt(i);
        const uint32_t vDur = (uint32_t)totalV;
        const uint32_t aDur = (uint32_t)a_.size() * 1024u;
        const uint32_t msDur = (uint32_t)(totalV * 1000ull / vScale);

        std::vector<uint8_t> body;
        {
            std::vector<uint8_t> b;
            mux::Be32(b, 0); mux::Be32(b, 0);
            mux::Be32(b, 1000);
            mux::Be32(b, msDur);
            mux::Be32(b, 0x00010000);
            mux::Be16(b, 0x0100); mux::Be16(b, 0);
            mux::Be32(b, 0); mux::Be32(b, 0);
            mux::Matrix(b);
            for (int i = 0; i < 6; ++i) mux::Be32(b, 0);
            mux::Be32(b, 3);
            mux::FullBox(body, "mvhd", 0, 0, b);
        }
        // ---- 视频轨 ----
        {
            std::vector<uint8_t> trak;
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be32(b, 1); mux::Be32(b, 0);
                mux::Be32(b, msDur);
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be16(b, 0); mux::Be16(b, 0);
                mux::Be16(b, 0); mux::Be16(b, 0);
                mux::Matrix(b);
                mux::Be32(b, (uint32_t)p_.w << 16);
                mux::Be32(b, (uint32_t)p_.h << 16);
                mux::FullBox(trak, "tkhd", 0, 7, b);
            }
            std::vector<uint8_t> mdia;
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be32(b, vScale); mux::Be32(b, vDur);
                mux::Be16(b, 0x55C4); mux::Be16(b, 0);
                mux::FullBox(mdia, "mdhd", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0);
                b.insert(b.end(), {'v', 'i', 'd', 'e'});
                mux::Be32(b, 0); mux::Be32(b, 0); mux::Be32(b, 0);
                const char* n = "VideoHandler";
                b.insert(b.end(), n, n + 12); b.push_back(0);
                mux::FullBox(mdia, "hdlr", 0, 0, b);
            }
            std::vector<uint8_t> minf;
            {
                std::vector<uint8_t> b;
                mux::Be16(b, 0); mux::Be16(b, 0); mux::Be16(b, 0); mux::Be16(b, 0);
                mux::FullBox(minf, "vmhd", 0, 1, b);
            }
            {
                std::vector<uint8_t> body;
                mux::Be32(body, 1);
                std::vector<uint8_t> url;
                mux::FullBox(body, "url ", 0, 1, url);
                std::vector<uint8_t> dref;
                mux::FullBox(dref, "dref", 0, 0, body);
                mux::Box(minf, "dinf", dref);
            }
            std::vector<uint8_t> stbl;
            {
                std::vector<uint8_t> stsd, entry;
                mux::Be32(stsd, 1);
                std::vector<uint8_t> avc1;
                for (int i = 0; i < 6; ++i) avc1.push_back(0);
                mux::Be16(avc1, 1);
                mux::Be16(avc1, 0); mux::Be16(avc1, 0);
                mux::Be32(avc1, 0); mux::Be32(avc1, 0); mux::Be32(avc1, 0);
                mux::Be16(avc1, (uint16_t)p_.w);
                mux::Be16(avc1, (uint16_t)p_.h);
                mux::Be32(avc1, 0x00480000); mux::Be32(avc1, 0x00480000);
                mux::Be32(avc1, 0); mux::Be16(avc1, 1);
                for (int i = 0; i < 32; ++i) avc1.push_back(0);
                mux::Be16(avc1, 0x0018); mux::Be16(avc1, 0xFFFF);
                mux::Box(avc1, "avcC", mux::AvcC(sps_, pps_));
                mux::Box(entry, "avc1", avc1);
                stsd.insert(stsd.end(), entry.begin(), entry.end());
                mux::FullBox(stbl, "stsd", 0, 0, stsd);
            }
            {
                std::vector<std::pair<uint32_t, uint32_t>> runs;
                for (size_t i = 0; i < v_.size(); ++i) {
                    const uint32_t d = vTicksAt(i);
                    if (!runs.empty() && runs.back().second == d) ++runs.back().first;
                    else runs.emplace_back(1u, d);
                }
                std::vector<uint8_t> b;
                mux::Be32(b, (uint32_t)runs.size());
                for (auto& r : runs) { mux::Be32(b, r.first); mux::Be32(b, r.second); }
                mux::FullBox(stbl, "stts", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                uint32_t n = 0;
                for (auto& s : v_) if (s.sync) ++n;
                mux::Be32(b, n);
                for (uint32_t i = 0; i < (uint32_t)v_.size(); ++i)
                    if (v_[i].sync) mux::Be32(b, i + 1);
                mux::FullBox(stbl, "stss", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 1);
                mux::Be32(b, 1); mux::Be32(b, 1); mux::Be32(b, 1);
                mux::FullBox(stbl, "stsc", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0);
                mux::Be32(b, (uint32_t)v_.size());
                for (auto& s : v_) mux::Be32(b, s.size);
                mux::FullBox(stbl, "stsz", 0, 0, b);
            }
            ChunkOffsets(stbl, v_);
            mux::Box(mdia, "minf", minf);
            mux::Box(mdia, "stbl", stbl);
            mux::Box(trak, "mdia", mdia);
            mux::Box(body, "trak", trak);
        }
        // ---- 音频轨 ----
        if (p_.hasAudio) {
            std::vector<uint8_t> trak;
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be32(b, 2); mux::Be32(b, 0);
                mux::Be32(b, msDur);
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be16(b, 0); mux::Be16(b, 0);
                mux::Be16(b, 0x0100); mux::Be16(b, 0);
                mux::Matrix(b);
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::FullBox(trak, "tkhd", 0, 7, b);
            }
            std::vector<uint8_t> mdia;
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0); mux::Be32(b, 0);
                mux::Be32(b, 48000); mux::Be32(b, aDur);
                mux::Be16(b, 0x55C4); mux::Be16(b, 0);
                mux::FullBox(mdia, "mdhd", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0);
                b.insert(b.end(), {'s', 'o', 'u', 'n'});
                mux::Be32(b, 0); mux::Be32(b, 0); mux::Be32(b, 0);
                const char* n = "SoundHandler";
                b.insert(b.end(), n, n + 12); b.push_back(0);
                mux::FullBox(mdia, "hdlr", 0, 0, b);
            }
            std::vector<uint8_t> minf;
            {
                std::vector<uint8_t> b;
                mux::Be16(b, 1); mux::Be16(b, 0); mux::Be16(b, 0); mux::Be16(b, 0);
                mux::FullBox(minf, "smhd", 0, 0, b);
            }
            {
                std::vector<uint8_t> body;
                mux::Be32(body, 1);
                std::vector<uint8_t> url;
                mux::FullBox(body, "url ", 0, 1, url);
                std::vector<uint8_t> dref;
                mux::FullBox(dref, "dref", 0, 0, body);
                mux::Box(minf, "dinf", dref);
            }
            std::vector<uint8_t> stbl;
            {
                std::vector<uint8_t> stsd, entry;
                mux::Be32(stsd, 1);
                std::vector<uint8_t> mp4a;
                for (int i = 0; i < 6; ++i) mp4a.push_back(0);
                mux::Be16(mp4a, 1);
                mux::Be32(mp4a, 0); mux::Be32(mp4a, 0);
                mux::Be16(mp4a, 2); mux::Be16(mp4a, 16);
                mux::Be16(mp4a, 0); mux::Be16(mp4a, 0);
                mux::Be32(mp4a, 48000u << 16);
                const uint8_t asc[2] = {0x11, 0x90};
                mux::Box(mp4a, "esds", mux::Esds(asc, 2));
                mux::Box(entry, "mp4a", mp4a);
                stsd.insert(stsd.end(), entry.begin(), entry.end());
                mux::FullBox(stbl, "stsd", 0, 0, stsd);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 1);
                mux::Be32(b, (uint32_t)a_.size());
                mux::Be32(b, 1024);
                mux::FullBox(stbl, "stts", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 1);
                mux::Be32(b, 1); mux::Be32(b, 1); mux::Be32(b, 1);
                mux::FullBox(stbl, "stsc", 0, 0, b);
            }
            {
                std::vector<uint8_t> b;
                mux::Be32(b, 0);
                mux::Be32(b, (uint32_t)a_.size());
                for (auto& s : a_) mux::Be32(b, s.size);
                mux::FullBox(stbl, "stsz", 0, 0, b);
            }
            ChunkOffsets(stbl, a_);
            mux::Box(mdia, "minf", minf);
            mux::Box(mdia, "stbl", stbl);
            mux::Box(trak, "mdia", mdia);
            mux::Box(body, "trak", trak);
        }

        std::vector<uint8_t> moov;
        mux::Box(moov, "moov", body);
        if (mux::WriteAll(f_, moov.data(), moov.size())) err_.clear();
        else err_ = "write moov failed";
    }

    FILE* f_ = nullptr;
    MuxParams p_;
    int64_t mdatPos_ = 0;
    int64_t dataStart_ = 0;
    std::vector<uint8_t> sps_, pps_;
    std::vector<mux::SampleRef> v_, a_;
    std::string err_;
};

// ============================================================================
//  Matroska（mkv）
// ============================================================================
namespace mkv {

inline void Id(std::vector<uint8_t>& b, uint32_t id) {
    if (id & 0xFF000000u) b.push_back((uint8_t)(id >> 24));
    if (id & 0x00FF0000u) b.push_back((uint8_t)(id >> 16));
    if (id & 0x0000FF00u) b.push_back((uint8_t)(id >> 8));
    b.push_back((uint8_t)id);
}
inline void Size(std::vector<uint8_t>& b, uint64_t v) {
    int len = 1;
    while (len < 8 && v >= (((uint64_t)1 << (7 * len)) - 1)) ++len;
    uint64_t x = v | ((uint64_t)1 << (7 * len));
    for (int i = len - 1; i >= 0; --i) b.push_back((uint8_t)(x >> (8 * i)));
}
inline void Size8(std::vector<uint8_t>& b, uint64_t v) {
    b.push_back(0x01);
    for (int i = 6; i >= 0; --i) b.push_back((uint8_t)(v >> (8 * i)));
}
inline void El(std::vector<uint8_t>& out, uint32_t id, const std::vector<uint8_t>& body) {
    Id(out, id); Size(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
}
inline void UInt(std::vector<uint8_t>& out, uint32_t id, uint64_t v) {
    std::vector<uint8_t> b;
    int len = 1;
    while (len < 8 && (v >> (8 * len))) ++len;
    for (int i = len - 1; i >= 0; --i) b.push_back((uint8_t)(v >> (8 * i)));
    El(out, id, b);
}
inline void Float(std::vector<uint8_t>& out, uint32_t id, double d) {
    std::vector<uint8_t> b(8);
    uint64_t u = 0;
    memcpy(&u, &d, 8);
    for (int i = 7; i >= 0; --i) b[7 - i] = (uint8_t)(u >> (8 * i));
    El(out, id, b);
}
inline void Str(std::vector<uint8_t>& out, uint32_t id, const char* s) {
    std::vector<uint8_t> b(s, s + strlen(s));
    El(out, id, b);
}
inline void Bin(std::vector<uint8_t>& out, uint32_t id, const std::vector<uint8_t>& v) {
    El(out, id, v);
}

}  // namespace mkv

class MkvWriter : public IMuxWriter {
public:
    ~MkvWriter() override { Close(); }
    const std::string& Error() const override { return err_; }

    bool Open(const MuxParams& p) override {
        Close();
        p_ = p;
        err_.clear();
#ifdef _WIN32
        if (fopen_s(&f_, p.path.c_str(), "wb") != 0) f_ = nullptr;
#else
        f_ = fopen(p.path.c_str(), "wb");
#endif
        if (!f_) { err_ = "open failed"; return false; }

        // EBML 头
        std::vector<uint8_t> h;
        {
            std::vector<uint8_t> b;
            mkv::UInt(b, 0x4286, 1);          // EBMLVersion
            mkv::UInt(b, 0x42F7, 1);          // EBMLReadVersion
            mkv::UInt(b, 0x42F2, 4);          // EBMLMaxIDLength
            mkv::UInt(b, 0x42F3, 8);          // EBMLMaxSizeLength
            mkv::Str(b, 0x4282, "matroska");  // DocType
            mkv::UInt(b, 0x4287, 4);          // DocTypeVersion
            mkv::UInt(b, 0x4285, 2);          // DocTypeReadVersion
            mkv::El(h, 0x1A45DFA3, b);
        }
        // Segment：未知长度，方便流式追加
        mkv::Id(h, 0x18538067);
        h.push_back(0x01);
        for (int i = 0; i < 7; ++i) h.push_back(0xFF);
        if (!mux::WriteAll(f_, h.data(), h.size())) { err_ = "write failed"; return false; }
        return true;
    }

    void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) override {
        sps_.assign(sps, sps + sl);
        pps_.assign(pps, pps + pl);
    }

    bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t dur100ns = 0) override {
        if (!f_) { err_ = "not open"; return false; }
        if (!headerDone_ && !WriteHeader()) return false;
        const int64_t ms = vMs_;
        vMs_ += dur100ns ? (int64_t)(dur100ns / 10000) : (1000 / (p_.fps > 0 ? p_.fps : 25));
        if (!Block(1, ms, avcc, len, sync)) return false;
        ++vCount_;
        return true;
    }

    bool AddAudio(const uint8_t* aac, size_t len) override {
        if (!f_ || !p_.hasAudio) return true;
        if (!headerDone_) {                       // 头还没写，先缓存
            aq_.emplace_back(aac, aac + len);
            return true;
        }
        const int64_t ms = (int64_t)aCount_ * 1024 * 1000 / 48000;
        if (!Block(2, ms, aac, len, true)) return false;
        ++aCount_;
        return true;
    }

    bool Flush() override {
        if (!f_) return true;
        return fflush(f_) == 0;
    }

    bool Finish() override {
        if (!f_) return true;
        if (!headerDone_ && !WriteHeader()) { Close(); return false; }
        FlushCluster();
        // 回填时长
        if (durPos_ > 0) {
            const int64_t cur = mux::Tell(f_);
            if (FMP4_SEEK(f_, durPos_, SEEK_SET) == 0) {
                const double ms = (double)std::max<int64_t>(vCount_ * 1000 / (p_.fps > 0 ? p_.fps : 25),
                                                            (int64_t)aCount_ * 1024 * 1000 / 48000);
                uint64_t u = 0;
                memcpy(&u, &ms, 8);
                uint8_t b[8];
                for (int i = 7; i >= 0; --i) b[7 - i] = (uint8_t)(u >> (8 * i));
                fwrite(b, 1, 8, f_);
            }
            FMP4_SEEK(f_, cur, SEEK_SET);
        }
        fflush(f_);
        mux::Sync(f_);
        Close();
        return err_.empty();
    }

private:
    void Close() {
        if (f_) { fclose(f_); f_ = nullptr; }
        aq_.clear();
        headerDone_ = false;
        vCount_ = aCount_ = 0;
        durPos_ = -1;
        clusterOpen_ = false;
    }

    bool WriteHeader() {
        // ---- Info ----
        std::vector<uint8_t> body;
        mkv::UInt(body, 0x2AD7B1, 1000000);      // TimecodeScale = 1ms
        mkv::Str(body, 0x4D80, "ScreenRec");
        mkv::Str(body, 0x5741, "ScreenRec");
        mkv::Id(body, 0x4489);                   // Duration（占位，结束时回填）
        body.push_back(0x88);
        const size_t durInBody = body.size();
        for (int i = 0; i < 8; ++i) body.push_back(0);

        const int64_t infoStart = mux::Tell(f_);
        {
            std::vector<uint8_t> out;
            mkv::Id(out, 0x1549A966);
            mkv::Size8(out, (uint64_t)body.size());
            out.insert(out.end(), body.begin(), body.end());
            if (!mux::WriteAll(f_, out.data(), out.size())) { err_ = "write failed"; return false; }
            durPos_ = infoStart + (int64_t)(out.size() - body.size()) + (int64_t)durInBody;
        }

        // ---- Tracks ----
        std::vector<uint8_t> tracksBody;
        {
            std::vector<uint8_t> te;
            mkv::UInt(te, 0xD7, 1);
            mkv::UInt(te, 0x73C5, 1);
            mkv::UInt(te, 0x83, 1);
            mkv::Str(te, 0x86, "V_MPEG4/ISO/AVC");
            mkv::Bin(te, 0x63A2, mux::AvcC(sps_, pps_));
            mkv::UInt(te, 0x23E383, (uint64_t)(1000000000ull / (p_.fps > 0 ? p_.fps : 25)));
            {
                std::vector<uint8_t> v;
                mkv::UInt(v, 0xB0, (uint64_t)p_.w);
                mkv::UInt(v, 0xBA, (uint64_t)p_.h);
                mkv::El(te, 0xE0, v);
            }
            mkv::El(tracksBody, 0xAE, te);
        }
        if (p_.hasAudio) {
            std::vector<uint8_t> te;
            mkv::UInt(te, 0xD7, 2);
            mkv::UInt(te, 0x73C5, 2);
            mkv::UInt(te, 0x83, 2);
            mkv::Str(te, 0x86, "A_AAC");
            std::vector<uint8_t> asc = {0x11, 0x90};
            mkv::Bin(te, 0x63A2, asc);
            {
                std::vector<uint8_t> a;
                mkv::Float(a, 0xB5, 48000.0);
                mkv::UInt(a, 0x9F, 2);
                mkv::El(te, 0xE1, a);
            }
            mkv::El(tracksBody, 0xAE, te);
        }
        std::vector<uint8_t> tracks;
        mkv::El(tracks, 0x1654AE6B, tracksBody);
        if (!mux::WriteAll(f_, tracks.data(), tracks.size())) { err_ = "write failed"; return false; }

        headerDone_ = true;

        // 补写之前缓存的音频
        for (auto& a : aq_) {
            const int64_t ms = (int64_t)aCount_ * 1024 * 1000 / 48000;
            if (!Block(2, ms, a.data(), a.size(), true)) return false;
            ++aCount_;
        }
        aq_.clear();
        return true;
    }

    bool Block(int track, int64_t ms, const uint8_t* data, size_t len, bool key) {
        if (!clusterOpen_) {
            clusterStartMs_ = ms;
            clusterBody_.clear();
            clusterOpen_ = true;
        }
        int64_t rel = ms - clusterStartMs_;
        if (rel > 30000 || (track == 1 && key && rel >= 1000)) {
            if (!FlushCluster()) return false;
            clusterStartMs_ = ms;
            clusterBody_.clear();
            clusterOpen_ = true;
            rel = 0;
        }
        std::vector<uint8_t> blk;
        mkv::Size(blk, (uint64_t)track);        // 轨道号 vint
        blk.push_back((uint8_t)((rel >> 8) & 0xFF));
        blk.push_back((uint8_t)(rel & 0xFF));
        blk.push_back(key ? 0x80 : 0x00);
        blk.insert(blk.end(), data, data + len);
        mkv::El(clusterBody_, 0xA3, blk);
        if (clusterBody_.size() > 4 * 1024 * 1024) return FlushCluster();
        return true;
    }

    bool FlushCluster() {
        if (!clusterOpen_ || !f_) return true;
        std::vector<uint8_t> body;
        mkv::UInt(body, 0xE7, (uint64_t)clusterStartMs_);
        body.insert(body.end(), clusterBody_.begin(), clusterBody_.end());
        std::vector<uint8_t> cl;
        mkv::El(cl, 0x1F43B675, body);
        if (!mux::WriteAll(f_, cl.data(), cl.size())) { err_ = "write failed"; return false; }
        clusterBody_.clear();
        clusterOpen_ = false;
        return true;
    }

    FILE* f_ = nullptr;
    MuxParams p_;
    std::vector<uint8_t> sps_, pps_;
    std::vector<std::vector<uint8_t>> aq_;
    std::vector<uint8_t> clusterBody_;
    int64_t clusterStartMs_ = 0;
    int64_t vCount_ = 0, aCount_ = 0;
    int64_t vMs_ = 0;
    int64_t durPos_ = -1;
    int64_t durPosInInfo_ = 0;
    bool headerDone_ = false;
    bool clusterOpen_ = false;
    std::string err_;
};

// ============================================================================
//  FLV
// ============================================================================
class FlvWriter : public IMuxWriter {
public:
    ~FlvWriter() override { Close(); }
    const std::string& Error() const override { return err_; }

    bool Open(const MuxParams& p) override {
        Close();
        p_ = p;
        err_.clear();
#ifdef _WIN32
        if (fopen_s(&f_, p.path.c_str(), "wb") != 0) f_ = nullptr;
#else
        f_ = fopen(p.path.c_str(), "wb");
#endif
        if (!f_) { err_ = "open failed"; return false; }
        const uint8_t hdr[13] = {'F', 'L', 'V', 1, 5, 0, 0, 0, 9, 0, 0, 0, 0};
        if (!mux::WriteAll(f_, hdr, sizeof(hdr))) { err_ = "write failed"; return false; }
        return true;
    }

    void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) override {
        sps_.assign(sps, sps + sl);
        pps_.assign(pps, pps + pl);
    }

    bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t dur100ns = 0) override {
        if (!f_) { err_ = "not open"; return false; }
        if (!seqVideo_) {
            if (!sps_.empty() && !WriteVideoSeqHeader()) return false;
        }
        std::vector<uint8_t> body;
        body.push_back((uint8_t)((sync ? 0x10 : 0x20) | 7));   // 帧类型 + AVC
        body.push_back(1);                                     // NALU
        body.push_back(0); body.push_back(0); body.push_back(0);
        body.insert(body.end(), avcc, avcc + len);
        const int64_t ms = vMs_;
        vMs_ += dur100ns ? (int64_t)(dur100ns / 10000) : (1000 / (p_.fps > 0 ? p_.fps : 25));
        ++vCount_;
        return Tag(9, ms, body);
    }

    bool AddAudio(const uint8_t* aac, size_t len) override {
        if (!f_ || !p_.hasAudio) return true;
        if (!seqAudio_) {
            if (!WriteAudioSeqHeader()) return false;
        }
        std::vector<uint8_t> body;
        body.push_back(0xAF);   // AAC, 44k, 16bit, stereo
        body.push_back(1);      // 裸帧
        body.insert(body.end(), aac, aac + len);
        const int64_t ms = (int64_t)aCount_ * 1024 * 1000 / 48000;
        ++aCount_;
        return Tag(8, ms, body);
    }

    bool Flush() override {
        if (!f_) return true;
        return fflush(f_) == 0;
    }

    bool Finish() override {
        if (!f_) return true;
        if (!seqVideo_) WriteVideoSeqHeader();
        if (p_.hasAudio && !seqAudio_) WriteAudioSeqHeader();
        fflush(f_);
        mux::Sync(f_);
        Close();
        return err_.empty();
    }

private:
    void Close() {
        if (f_) { fclose(f_); f_ = nullptr; }
        seqVideo_ = seqAudio_ = false;
        vMs_ = 0;
        vCount_ = aCount_ = 0;
    }

    bool WriteVideoSeqHeader() {
        seqVideo_ = true;
        if (sps_.empty()) { seqVideo_ = false; return true; }
        std::vector<uint8_t> body;
        body.push_back(0x17);
        body.push_back(0);
        body.push_back(0); body.push_back(0); body.push_back(0);
        const std::vector<uint8_t> avcc = mux::AvcC(sps_, pps_);
        body.insert(body.end(), avcc.begin(), avcc.end());
        return Tag(9, 0, body);
    }

    bool WriteAudioSeqHeader() {
        seqAudio_ = true;
        if (!p_.hasAudio) return true;
        std::vector<uint8_t> body;
        body.push_back(0xAF);
        body.push_back(0);
        body.push_back(0x11);
        body.push_back(0x90);
        return Tag(8, 0, body);
    }

    bool Tag(uint8_t type, int64_t ms, const std::vector<uint8_t>& body) {
        if (!f_) return false;
        std::vector<uint8_t> h;
        h.push_back(type);
        const uint32_t n = (uint32_t)body.size();
        h.push_back((uint8_t)(n >> 16)); h.push_back((uint8_t)(n >> 8)); h.push_back((uint8_t)n);
        h.push_back((uint8_t)((ms >> 16) & 0xFF));
        h.push_back((uint8_t)((ms >> 8) & 0xFF));
        h.push_back((uint8_t)(ms & 0xFF));
        h.push_back((uint8_t)((ms >> 24) & 0xFF));
        h.push_back(0); h.push_back(0); h.push_back(0);
        if (!mux::WriteAll(f_, h.data(), h.size())) { err_ = "write failed"; return false; }
        if (!mux::WriteAll(f_, body.data(), body.size())) { err_ = "write failed"; return false; }
        std::vector<uint8_t> tail;
        mux::Be32(tail, 11 + n);
        if (!mux::WriteAll(f_, tail.data(), tail.size())) { err_ = "write failed"; return false; }
        return true;
    }

    FILE* f_ = nullptr;
    MuxParams p_;
    std::vector<uint8_t> sps_, pps_;
    int64_t vCount_ = 0, aCount_ = 0;
    bool seqVideo_ = false, seqAudio_ = false;
    int64_t vMs_ = 0;
    std::string err_;
};

// ============================================================================
//  fMP4 适配器 + 工厂
// ============================================================================
class Fmp4Writer : public IMuxWriter {
public:
    ~Fmp4Writer() override {}
    const std::string& Error() const override { return err_; }

    bool Open(const MuxParams& p) override {
        p_ = p;
        mux_.SetFragmentFrames(p.fps > 0 ? p.fps : 25);
        if (!mux_.Open(p.path.c_str(), p.w, p.h, p.fps, p.hasAudio)) {
            err_ = mux_.LastError();
            return false;
        }
        return true;
    }
    void SetParamSets(const uint8_t* sps, size_t sl, const uint8_t* pps, size_t pl) override {
        mux_.SetParamSets(sps, sl, pps, pl);
    }
    bool AddVideo(const uint8_t* avcc, size_t len, bool sync, uint32_t dur100ns = 0) override {
        uint32_t ticks = 0;
        if (dur100ns) {
            const uint64_t scale = (uint64_t)(p_.fps > 0 ? p_.fps : 25) * 1000ull;
            ticks = (uint32_t)((uint64_t)dur100ns * scale / 10000000ull);
            if (ticks == 0) ticks = 1;
        }
        if (!mux_.AddVideo(avcc, len, sync, ticks)) { err_ = mux_.LastError(); return false; }
        return true;
    }
    bool AddAudio(const uint8_t* aac, size_t len) override {
        if (!mux_.AddAudio(aac, len)) { err_ = mux_.LastError(); return false; }
        return true;
    }
    bool Flush() override { return mux_.Flush(); }
    bool Finish() override {
        if (!mux_.Finish()) { err_ = mux_.LastError(); return false; }
        return true;
    }

private:
    MuxParams p_;
    Fmp4Muxer mux_;
    std::string err_;
};

inline IMuxWriter* CreateMuxWriter(MuxFormat f) {
    switch (f) {
        case MuxFormat::MP4Frag: return new Fmp4Writer();
        case MuxFormat::MP4:
        case MuxFormat::MOV:     return new Mp4StdWriter();
        case MuxFormat::MKV:     return new MkvWriter();
        case MuxFormat::FLV:     return new FlvWriter();
    }
    return new Fmp4Writer();
}
