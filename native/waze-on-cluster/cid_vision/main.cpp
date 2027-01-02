// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 BMW G38 ID7 HUD Mod Contributors
//
// Clean-room on-demand Amap / CarPlay CID lane-guidance vision daemon for BMW iDrive 7.
// Sleeps at 0% CPU via Linux inotify whenever waze-on-cluster is idle or receives native
// iAP2 lane guidance. Captures single 1920x720 center-screen frames via /usr/bin/winston-grabber
// ONLY when active lane extraction is requested, publishing compact vector specs and crisp
// RGBA cutouts to /dev/shm/woc-vision/.

#include "amap_lane_detector.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {

constexpr int64_t kDeadmanMs = 6000;
constexpr int64_t kGrabChangingMs = 450;
constexpr int64_t kGrabStaticMs = 750;
constexpr int64_t kGrabNoCardMs = 800;
constexpr int64_t kGrabTimeoutMs = 2500;
constexpr uint32_t kLaneRgbaMagic = 0x4E4C4357u; // "WCLN"

volatile sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint64_t sampleFingerprint(const uint8_t *frame, uint32_t fw, uint32_t fh, g38_vision::PixelFormat fmt) {
    if (!frame || fw < 160 || fh < 90) return 0;
    const size_t bpp = (fmt == g38_vision::PixelFormat::RGB24) ? 3 : 4;
    uint64_t h = 14695981039346656037ULL;
    const uint32_t y0 = (uint32_t)(fh * 0.04f), y1 = (uint32_t)(fh * 0.58f);
    for (uint32_t y = y0; y < y1; y += 16) {
        for (uint32_t x = (uint32_t)(fw * 0.05f); x < (uint32_t)(fw * 0.96f); x += 24) {
            const size_t o = ((size_t)y * fw + x) * bpp;
            h ^= frame[o];     h *= 1099511628211ULL;
            h ^= frame[o + 1]; h *= 1099511628211ULL;
            h ^= frame[o + 2]; h *= 1099511628211ULL;
        }
    }
    return h;
}

bool matchFrameDims(size_t fsize, uint32_t *fwOut, uint32_t *fhOut, g38_vision::PixelFormat *fmtOut) {
    struct Mode { uint32_t w, h; size_t bpp; g38_vision::PixelFormat fmt; };
    static const Mode kModes[] = {
        {1920, 720, 4, g38_vision::PixelFormat::BGRA32},
        {1920, 720, 3, g38_vision::PixelFormat::RGB24},
        {1440, 540, 4, g38_vision::PixelFormat::BGRA32},
        {1440, 540, 3, g38_vision::PixelFormat::RGB24},
        {1280, 480, 4, g38_vision::PixelFormat::BGRA32},
        {1280, 480, 3, g38_vision::PixelFormat::RGB24},
    };
    for (const auto &m : kModes) {
        if (fsize == (size_t)m.w * m.h * m.bpp) {
            *fwOut = m.w; *fhOut = m.h; *fmtOut = m.fmt;
            return true;
        }
    }
    return false;
}

bool readFileStr(const std::string &path, std::string *out, time_t *mtimeOut = nullptr) {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return false;
    if (mtimeOut) *mtimeOut = st.st_mtime;
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    out->clear();
    char buf[1024];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
        out->append(buf, n);
        if (out->size() > 8192) break;
    }
    std::fclose(fp);
    return true;
}

bool writeAtomic(const std::string &path, const void *data, size_t len) {
    const std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const size_t w = len > 0 ? std::fwrite(data, 1, len, fp) : 0;
    std::fclose(fp);
    if (w != len) { ::unlink(tmp.c_str()); return false; }
    ::chmod(tmp.c_str(), 0644);
    if (::rename(tmp.c_str(), path.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
    return true;
}

void writeDiagPpm(const std::string &path, const uint8_t *frame, uint32_t fw, uint32_t fh,
                  g38_vision::PixelFormat fmt) {
    if (!frame || fw < 320 || fh < 180) return;
    const uint32_t dw = fw / 4, dh = fh / 4;
    std::string out;
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", dw, dh);
    out.assign(hdr);
    out.reserve(out.size() + (size_t)dw * dh * 3);
    const size_t bpp = (fmt == g38_vision::PixelFormat::RGB24) ? 3 : 4;
    for (uint32_t y = 0; y < dh; y++) {
        for (uint32_t x = 0; x < dw; x++) {
            const size_t o = ((size_t)(y * 4) * fw + (x * 4)) * bpp;
            if (bpp == 3) {
                out.push_back((char)frame[o]);
                out.push_back((char)frame[o + 1]);
                out.push_back((char)frame[o + 2]);
            } else {
                out.push_back((char)frame[o + 2]);
                out.push_back((char)frame[o + 1]);
                out.push_back((char)frame[o]);
            }
        }
    }
    writeAtomic(path, out.data(), out.size());
}

bool readControlActive(const std::string &shmDir) {
    std::string txt;
    time_t mtime = 0;
    if (!readFileStr(shmDir + "/control.json", &txt, &mtime)) return false;
    const time_t nowWall = std::time(nullptr);
    if (nowWall > mtime && (int64_t)(nowWall - mtime) * 1000 > kDeadmanMs) return false;
    return txt.find("\"active\":true") != std::string::npos ||
           txt.find("\"active\": true") != std::string::npos ||
           txt.find("\"active\":1") != std::string::npos;
}

bool runGrabber(char *const argv[], int *codeOut, std::string *errOut) {
    int errPipe[2] = {-1, -1};
    const bool hasPipe = (::pipe(errPipe) == 0);
    if (hasPipe) ::fcntl(errPipe[0], F_SETFL, O_NONBLOCK);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (hasPipe) {
        posix_spawn_file_actions_adddup2(&fa, errPipe[1], STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, errPipe[0]);
        posix_spawn_file_actions_addclose(&fa, errPipe[1]);
    } else {
        posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }

    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, argv[0], &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (hasPipe) ::close(errPipe[1]);
    if (rc != 0 || pid <= 0) {
        if (hasPipe) ::close(errPipe[0]);
        if (codeOut) *codeOut = -1;
        if (errOut) *errOut = std::strerror(rc);
        return false;
    }

    std::string errTxt;
    auto drain = [&]() {
        if (!hasPipe) return;
        char b[256];
        ssize_t r;
        while ((r = ::read(errPipe[0], b, sizeof(b))) > 0) {
            if (errTxt.size() < 256) errTxt.append(b, (size_t)r);
        }
    };

    const int64_t t0 = nowMs();
    int st = 0;
    bool exited = false;
    while (!gStop) {
        drain();
        if (::waitpid(pid, &st, WNOHANG) == pid) { exited = true; break; }
        if (nowMs() - t0 >= kGrabTimeoutMs) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &st, 0);
            break;
        }
        if (hasPipe) {
            struct pollfd pfd{errPipe[0], POLLIN, 0};
            ::poll(&pfd, 1, 25);
        } else {
            ::usleep(25000);
        }
    }
    drain();
    if (hasPipe) ::close(errPipe[0]);
    if (!exited) {
        if (codeOut) *codeOut = -2;
        if (errOut) *errOut = "timeout";
        return false;
    }
    if (codeOut) *codeOut = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (errOut) *errOut = errTxt;
    return true;
}

bool captureCidFrame(const std::string &shmDir, std::vector<uint8_t> *buf,
                     uint32_t *fwOut, uint32_t *fhOut, g38_vision::PixelFormat *fmtOut,
                     std::string *errOut) {
    const std::string rawPath = shmDir + "/center.rgb";
    const char *bin = "/usr/bin/winston-grabber";
    char *primary[] = {
        const_cast<char *>(bin), const_cast<char *>("-s"), const_cast<char *>("center"),
        const_cast<char *>("-n"), const_cast<char *>("1"), const_cast<char *>(rawPath.c_str()), nullptr
    };
    char *fallback[] = {
        const_cast<char *>(bin), const_cast<char *>("--screen=center"),
        const_cast<char *>("--geometry=1920x720"), const_cast<char *>("--num-frames=1"),
        const_cast<char *>("--pipeline=rgb,file"), const_cast<char *>(rawPath.c_str()), nullptr
    };
    char *const *attempts[2] = {primary, fallback};
    size_t matched = 0;
    std::string combined;
    for (int a = 0; a < 2; a++) {
        ::unlink(rawPath.c_str());
        int code = 0;
        std::string err;
        if (!runGrabber(attempts[a], &code, &err)) {
            if (!combined.empty()) combined += " | ";
            combined += err;
            continue;
        }
        struct stat st;
        if (::stat(rawPath.c_str(), &st) == 0 && st.st_size > 0 &&
            matchFrameDims((size_t)st.st_size, fwOut, fhOut, fmtOut)) {
            matched = (size_t)st.st_size;
            break;
        }
        ::unlink(rawPath.c_str());
    }
    if (matched == 0) {
        if (errOut) *errOut = combined.empty() ? "capture_failed" : combined;
        return false;
    }
    FILE *fp = std::fopen(rawPath.c_str(), "rb");
    if (!fp) { ::unlink(rawPath.c_str()); return false; }
    if (buf->size() != matched) buf->resize(matched);
    const size_t nr = std::fread(buf->data(), 1, matched, fp);
    std::fclose(fp);
    ::unlink(rawPath.c_str());
    return nr == matched;
}

struct LaneRgbaHeader {
    uint32_t magic;
    uint32_t w;
    uint32_t h;
    uint32_t flags;
    uint64_t hash;
};

void publishOff(const std::string &shmDir) {
    static const char kOff[] = "0\n";
    writeAtomic(shmDir + "/lane.spec", kOff, sizeof(kOff) - 1);
}

void publishResult(const std::string &shmDir, const g38_vision::DetectionResult &r, uint64_t *lastHash) {
    const uint32_t iw = r.cutout.w, ih = r.cutout.h;
    const bool hasImg = iw > 0 && ih > 0 && r.cutout.rgba.size() == (size_t)iw * ih * 4;
    if (hasImg && r.cutout.hash != *lastHash) {
        LaneRgbaHeader hdr{kLaneRgbaMagic, iw, ih, r.hasUnclassified ? 1u : 0u, r.cutout.hash};
        std::vector<uint8_t> blob(sizeof(hdr) + r.cutout.rgba.size());
        std::memcpy(blob.data(), &hdr, sizeof(hdr));
        std::memcpy(blob.data() + sizeof(hdr), r.cutout.rgba.data(), r.cutout.rgba.size());
        if (writeAtomic(shmDir + "/lane.rgba", blob.data(), blob.size())) *lastHash = r.cutout.hash;
    }
    char meta[512];
    const int n = std::snprintf(meta, sizeof(meta), "1\n%s\n%s\n%llu\n%u %u %u\n",
                                r.appName.empty() ? "amap" : r.appName.c_str(),
                                r.spec.c_str(),
                                (unsigned long long)r.cutout.hash,
                                (unsigned)iw, (unsigned)ih,
                                r.hasUnclassified ? 1u : 0u);
    if (n > 0) writeAtomic(shmDir + "/lane.spec", meta, (size_t)n);
}

class ShmWatcher {
public:
    explicit ShmWatcher(const std::string &dir) {
        fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd_ >= 0) wd_ = ::inotify_add_watch(fd_, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    }
    ~ShmWatcher() {
        if (wd_ >= 0 && fd_ >= 0) ::inotify_rm_watch(fd_, wd_);
        if (fd_ >= 0) ::close(fd_);
    }
    void waitMs(int ms) {
        if (fd_ < 0) { ::usleep((useconds_t)(std::max(10, ms) * 1000)); return; }
        struct pollfd pfd{fd_, POLLIN, 0};
        if (::poll(&pfd, 1, ms) > 0 && (pfd.revents & POLLIN)) {
            char b[512];
            while (::read(fd_, b, sizeof(b)) > 0) {}
        }
    }
    void drain() {
        if (fd_ < 0) return;
        char b[512];
        while (::read(fd_, b, sizeof(b)) > 0) {}
    }
private:
    int fd_ = -1, wd_ = -1;
};

}  // namespace

int main(int argc, char **argv) {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGPIPE, SIG_IGN);
    ::umask(0);

    std::string shmDir = "/dev/shm/woc-vision";
    for (int i = 1; i + 1 < argc; i++) {
        if (std::strcmp(argv[i], "--shm") == 0) shmDir = argv[++i];
    }
    ::mkdir(shmDir.c_str(), 0777);

    g38_vision::AmapLaneDetector detector;
    ShmWatcher watcher(shmDir);
    std::vector<uint8_t> frame;
    bool wasActive = false;
    uint64_t lastFp = 0, lastRgbaHash = 0;
    int64_t lastPpmMs = 0;
    uint64_t grabs = 0, hits = 0;

    publishOff(shmDir);

    while (!gStop) {
        if (!readControlActive(shmDir)) {
            if (wasActive) {
                wasActive = false;
                detector.reset();
                lastFp = 0;
                publishOff(shmDir);
                watcher.drain();
            }
            watcher.waitMs(2500);
            continue;
        }
        wasActive = true;

        uint32_t fw = 0, fh = 0;
        g38_vision::PixelFormat fmt = g38_vision::PixelFormat::BGRA32;
        std::string err;
        if (!captureCidFrame(shmDir, &frame, &fw, &fh, &fmt, &err)) {
            char diag[256];
            std::snprintf(diag, sizeof(diag), "state=capture_err err=%s grabs=%llu hits=%llu\n",
                          err.c_str(), (unsigned long long)grabs, (unsigned long long)hits);
            writeAtomic(shmDir + "/diag.txt", diag, std::strlen(diag));
            watcher.waitMs(1200);
            continue;
        }
        grabs++;

        const int64_t tNow = nowMs();
        if (lastPpmMs == 0 || tNow - lastPpmMs >= 10000) {
            writeDiagPpm(shmDir + "/diag_cid.ppm", frame.data(), fw, fh, fmt);
            lastPpmMs = tNow;
        }

        const uint64_t fp = sampleFingerprint(frame.data(), fw, fh, fmt);
        const bool sameFrame = (fp != 0 && fp == lastFp);
        lastFp = fp;

        const g38_vision::DetectionResult res = detector.detect(frame.data(), fw, fh, fmt);
        if (res.active) {
            hits++;
            publishResult(shmDir, res, &lastRgbaHash);
        } else {
            publishOff(shmDir);
        }

        char diag[512];
        std::snprintf(diag, sizeof(diag), "state=%s %s grabs=%llu hits=%llu\n",
                      res.active ? "active" : "no_lanes", res.diag.c_str(),
                      (unsigned long long)grabs, (unsigned long long)hits);
        writeAtomic(shmDir + "/diag.txt", diag, std::strlen(diag));

        /* Sleep cleanly without being woken up by our own diag.txt/lane.spec writes!
         * Check control.json every 120ms so pause/Settings-open stops immediately. */
        const int64_t waitMs = res.active ? (sameFrame ? kGrabStaticMs : kGrabChangingMs) : kGrabNoCardMs;
        const int64_t wakeAt = nowMs() + waitMs;
        while (!gStop && nowMs() < wakeAt) {
            const int64_t rem = wakeAt - nowMs();
            const int chunk = (int)std::min<int64_t>(rem, 120);
            if (chunk > 0) ::poll(nullptr, 0, chunk);
            if (!readControlActive(shmDir)) break;
        }
        watcher.drain();
    }

    publishOff(shmDir);
    return 0;
}
