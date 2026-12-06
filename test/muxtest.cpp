// Linux 下验证 fmp4.h 的测试程序（不属于 Windows 程序，仅用于自测）
// 用法: ./muxtest v.h264 a.aac out.mp4 [fps] [fragFrames]
#include "../src/fmp4.h"
#include "../src/muxer.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::vector<uint8_t> ReadAll(const char* p) {
    std::vector<uint8_t> v;
    FILE* f = fopen(p, "rb");
    if (!f) { fprintf(stderr, "open %s fail\n", p); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    v.resize((size_t)n);
    if (n && fread(v.data(), 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "read fail\n"); exit(2); }
    fclose(f);
    return v;
}

struct Nal { size_t off, len; int type; };

static std::vector<Nal> SplitAnnexB(const std::vector<uint8_t>& d) {
    std::vector<Nal> out;
    size_t i = 0, start = SIZE_MAX;
    while (i + 3 <= d.size()) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != SIZE_MAX) {
                size_t end = i;
                while (end > start && d[end - 1] == 0) --end;
                out.push_back({start, end - start, d[start] & 0x1F});
            }
            i += 3;
            start = i;
        } else {
            ++i;
        }
    }
    if (start != SIZE_MAX && start < d.size())
        out.push_back({start, d.size() - start, d[start] & 0x1F});
    return out;
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s v.h264 a.aac out.mp4 [fps] [frag]\n", argv[0]); return 2; }
    int fps = argc > 4 ? atoi(argv[4]) : 20;
    int frag = argc > 5 ? atoi(argv[5]) : 40;

    auto hv = ReadAll(argv[1]);
    auto aa = ReadAll(argv[2]);
    auto nals = SplitAnnexB(hv);
    printf("nals=%zu\n", nals.size());

    // 提取 SPS / PPS
    std::vector<uint8_t> sps, pps;
    for (auto& n : nals) {
        if (n.type == 7 && sps.empty()) sps.assign(hv.begin() + n.off, hv.begin() + n.off + n.len);
        if (n.type == 8 && pps.empty()) pps.assign(hv.begin() + n.off, hv.begin() + n.off + n.len);
    }
    printf("sps=%zu pps=%zu\n", sps.size(), pps.size());

    // 组装访问单元（以 first_mb_in_slice==0 或 AUD 作为新图起点）
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> cur;
    bool curHasSlice = false;
    for (auto& n : nals) {
        if (n.type == 7 || n.type == 8) continue;   // 参数集写入 avcC
        if (n.type == 9) {                          // AUD
            if (!cur.empty()) { aus.push_back(cur); cur.clear(); }
            curHasSlice = false;
            continue;
        }
        bool newPic = false;
        if (n.type == 1 || n.type == 5) {
            if (n.len > 1) {
                uint8_t b = hv[n.off + 1];
                if (b & 0x80) newPic = true;        // first_mb_in_slice == 0
            }
            if (curHasSlice && newPic) { aus.push_back(cur); cur.clear(); curHasSlice = false; }
            curHasSlice = true;
        }
        uint8_t len[4] = {(uint8_t)(n.len >> 24), (uint8_t)(n.len >> 16), (uint8_t)(n.len >> 8), (uint8_t)n.len};
        cur.insert(cur.end(), len, len + 4);
        cur.insert(cur.end(), hv.begin() + n.off, hv.begin() + n.off + n.len);
    }
    if (!cur.empty()) aus.push_back(cur);
    printf("aus=%zu\n", aus.size());

    // ADTS 拆帧
    std::vector<std::vector<uint8_t>> af;
    size_t p = 0;
    while (p + 7 <= aa.size()) {
        if (aa[p] != 0xFF || (aa[p + 1] & 0xF0) != 0xF0) { ++p; continue; }
        size_t len = ((size_t)(aa[p + 3] & 0x03) << 11) | ((size_t)aa[p + 4] << 3) | (aa[p + 5] >> 5);
        size_t hdr = (aa[p + 1] & 0x01) ? 7 : 9;
        if (len < hdr || p + len > aa.size()) break;
        af.emplace_back(aa.begin() + p + hdr, aa.begin() + p + len);
        p += len;
    }
    printf("aac frames=%zu\n", af.size());

    const char* ext = strrchr(argv[3], '.');
    MuxFormat fmt = MuxFormat::MP4Frag;
    if (ext) {
        if (!strcmp(ext, ".fmp4")) fmt = MuxFormat::MP4Frag;
        else if (!strcmp(ext, ".mp4")) fmt = MuxFormat::MP4;
        else if (!strcmp(ext, ".mov")) fmt = MuxFormat::MOV;
        else if (!strcmp(ext, ".mkv")) fmt = MuxFormat::MKV;
        else if (!strcmp(ext, ".flv")) fmt = MuxFormat::FLV;
    }
    IMuxWriter* w = CreateMuxWriter(fmt);
    bool hasAudio = (aa.size() > 0);
    MuxParams mp;
    mp.path = argv[3];
    mp.w = 640; mp.h = 360; mp.fps = fps; mp.hasAudio = hasAudio; mp.format = fmt;
    if (!w->Open(mp)) { fprintf(stderr, "open fail: %s\n", w->Error().c_str()); return 2; }
    w->SetParamSets(sps.data(), sps.size(), pps.data(), pps.size());

    const bool vardur = argc > 6 && atoi(argv[6]) != 0;   // 模拟掉帧：每隔一帧双倍间隔
    size_t ai = 0;
    int fidx = 0;
    int vidx = 0;
    for (auto& au : aus) {
        // 按时间轴推进音频：先补上到本帧起点之前的音频
        uint64_t aTarget = (uint64_t)fidx * 1024ull * 48000ull / (uint64_t)(fps * 1000);
        while (ai < af.size() && (uint64_t)ai * 1024 < aTarget) {
            if (!w->AddAudio(af[ai].data(), af[ai].size())) { fprintf(stderr, "add audio fail: %s\n", w->Error().c_str()); return 3; }
            ++ai;
        }
        bool sync = false;
        // 判断是否含 IDR（5）
        for (size_t q = 0; q + 4 < au.size();) {
            uint32_t l = ((uint32_t)au[q] << 24) | ((uint32_t)au[q + 1] << 16) |
                         ((uint32_t)au[q + 2] << 8) | au[q + 3];
            if (q + 4 + l > au.size()) break;
            if ((au[q + 4] & 0x1F) == 5) sync = true;
            q += 4 + l;
        }
        {
            uint32_t d = 0;
            if (vardur) {
                const int step = (vidx % 3 == 2) ? 2 : 1;   // 每三帧有一帧覆盖两帧时长
                d = (uint32_t)(step * 10000000 / fps);
            }
            if (!w->AddVideo(au.data(), au.size(), sync, d)) { fprintf(stderr, "add video fail: %s\n", w->Error().c_str()); return 3; }
        }
        ++fidx; ++vidx;
    }
    while (ai < af.size()) {
        if (!w->AddAudio(af[ai].data(), af[ai].size())) { fprintf(stderr, "add audio fail\n"); return 3; }
        ++ai;
    }
    if (!w->Finish()) { fprintf(stderr, "finish fail: %s\n", w->Error().c_str()); return 3; }
    printf("done: %s\n", argv[3]);
    delete w;
    return 0;
}
