// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Hyperionism (ID7 Cockpit+ Contributors)
// Copyright (C) 2026 BMW G38 ID7 HUD Mod Contributors
//
// Lightweight on-demand CID lane-guidance vision daemon for BMW iDrive 7.
// Captures single 1920x720 center-display frames via /usr/bin/winston-grabber
// ONLY while waze-on-cluster requests active lane extraction (navigating with
// Amap/CarPlay when native iAP2 lanes are absent). Sleeps at 0% CPU via Linux
// inotify whenever dormant.

#include "vision_core.h"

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

constexpr int64_t kDeadmanMs = 15000;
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

uint64_t computeRegionFingerprint(const uint8_t *frame, uint32_t fw, uint32_t fh,
                                  cockpit_vision::PixelFormat fmt) {
    if (!frame || fw < 160 || fh < 90) return 0;
    const size_t bpp = (fmt == cockpit_vision::PixelFormat::RGB24) ? 3 : 4;
    uint64_t h = 14695981039346656037ULL;
    const int y0 = (int)(fh * 0.04f);
    const int y1 = (int)(fh * 0.94f);
    const int bands[2][2] = {
        {(int)(fw * 0.06f), (int)(fw * 0.44f)},
        {(int)(fw * 0.56f), (int)(fw * 0.94f)},
    };
    for (int b = 0; b < 2; b++) {
        for (int y = y0; y < y1; y += 16) {
            for (int x = bands[b][0]; x < bands[b][1]; x += 16) {
                const size_t o = ((size_t)y * fw + (size_t)x) * bpp;
                h ^= (uint64_t)frame[o];     h *= 1099511628211ULL;
                h ^= (uint64_t)frame[o + 1]; h *= 1099511628211ULL;
                h ^= (uint64_t)frame[o + 2]; h *= 1099511628211ULL;
            }
        }
    }
    return h;
}

bool matchFrameDims(size_t fsize, uint32_t *fwOut, uint32_t *fhOut,
                    cockpit_vision::PixelFormat *fmtOut) {
    struct Mode { uint32_t w; uint32_t h; size_t bpp; cockpit_vision::PixelFormat fmt; };
    static const Mode kModes[] = {
        {1920, 720, 4, cockpit_vision::PixelFormat::BGRA32},
        {1920, 720, 3, cockpit_vision::PixelFormat::RGB24},
        {1440, 540, 4, cockpit_vision::PixelFormat::BGRA32},
        {1440, 540, 3, cockpit_vision::PixelFormat::RGB24},
        {1280, 480, 4, cockpit_vision::PixelFormat::BGRA32},
        {1280, 480, 3, cockpit_vision::PixelFormat::RGB24},
    };
    for (const auto &m : kModes) {
        if (fsize == (size_t)m.w * (size_t)m.h * m.bpp) {
            *fwOut = m.w;
            *fhOut = m.h;
            *fmtOut = m.fmt;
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
    if (w != len) {
        ::unlink(tmp.c_str());
        return false;
    }
    ::chmod(tmp.c_str(), 0644);
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool jsonBool(const std::string &s, const char *key, bool defVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = s.find(pat);
    if (p == std::string::npos) return defVal;
    p = s.find(':', p + pat.size());
    if (p == std::string::npos) return defVal;
    p++;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) p++;
    if (s.compare(p, 4, "true") == 0) return true;
    if (s.compare(p, 5, "false") == 0) return false;
    return defVal;
}

unsigned jsonUint(const std::string &s, const char *key, unsigned defVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = s.find(pat);
    if (p == std::string::npos) return defVal;
    p = s.find(':', p + pat.size());
    if (p == std::string::npos) return defVal;
    return (unsigned)std::strtoul(s.c_str() + p + 1, nullptr, 10);
}

struct ControlState {
    bool active = false;
    unsigned epoch = 0;
};

struct ControlTracker {
    time_t lastMtime = 0;
    std::string lastBody;
    int64_t lastSeenMonoMs = 0;
    bool everSeen = false;
};

ControlState readControl(const std::string &shmDir, int64_t monoNowMs, ControlTracker *tr) {
    ControlState c;
    std::string body;
    time_t mt = 0;
    if (!readFileStr(shmDir + "/control.json", &body, &mt)) {
        tr->everSeen = false;
        return c;
    }
    if (!tr->everSeen || mt != tr->lastMtime || body != tr->lastBody) {
        tr->everSeen = true;
        tr->lastMtime = mt;
        tr->lastBody = body;
        tr->lastSeenMonoMs = monoNowMs;
    } else if (monoNowMs - tr->lastSeenMonoMs > kDeadmanMs) {
        return c;
    }
    c.active = jsonBool(body, "active", false);
    c.epoch = jsonUint(body, "epoch", 0);
    return c;
}

bool runGrabberOnce(char *const argv[], int *exitCodeOut, std::string *stderrOut) {
    std::vector<char *> envp;
    bool hasXdg = false, hasWayland = false;
    for (char **e = environ; e && *e; ++e) {
        if (std::strncmp(*e, "XDG_RUNTIME_DIR=", 16) == 0) hasXdg = true;
        if (std::strncmp(*e, "WAYLAND_DISPLAY=", 16) == 0) hasWayland = true;
        envp.push_back(*e);
    }
    static char kXdg[] = "XDG_RUNTIME_DIR=/run/wayland";
    static char kWl[] = "WAYLAND_DISPLAY=wayland-0";
    if (!hasXdg) envp.push_back(kXdg);
    if (!hasWayland) envp.push_back(kWl);
    envp.push_back(nullptr);

    int errPipe[2] = {-1, -1};
    const bool hasPipe = (::pipe(errPipe) == 0);
    if (hasPipe) {
        ::fcntl(errPipe[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(errPipe[1], F_SETFD, FD_CLOEXEC);
        ::fcntl(errPipe[0], F_SETFL, ::fcntl(errPipe[0], F_GETFL, 0) | O_NONBLOCK);
    }

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    if (hasPipe) {
        posix_spawn_file_actions_adddup2(&fa, errPipe[1], 2);
        posix_spawn_file_actions_addclose(&fa, errPipe[0]);
        posix_spawn_file_actions_addclose(&fa, errPipe[1]);
    } else {
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    }
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    posix_spawnattr_setsigmask(&at, &emptyMask);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK);

    pid_t pid = -1;
    const int spErr = ::posix_spawn(&pid, argv[0], &fa, &at, argv, envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (hasPipe) ::close(errPipe[1]);

    if (spErr != 0 || pid <= 0) {
        if (hasPipe) ::close(errPipe[0]);
        if (exitCodeOut) *exitCodeOut = -1;
        if (stderrOut) *stderrOut = std::string("posix_spawn failed: ") + std::strerror(spErr);
        return false;
    }

    std::string stderrText;
    auto drainErr = [&]() {
        if (!hasPipe) return;
        char buf[256];
        for (;;) {
            const ssize_t n = ::read(errPipe[0], buf, sizeof(buf));
            if (n > 0) {
                if (stderrText.size() < 240) stderrText.append(buf, (size_t)n);
            } else {
                break;
            }
        }
    };

    const int64_t t0 = nowMs();
    int st = 0;
    bool exited = false;
    while (!gStop) {
        drainErr();
        const pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid) { exited = true; break; }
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
    drainErr();
    if (hasPipe) ::close(errPipe[0]);

    if (!exited) {
        if (exitCodeOut) *exitCodeOut = -2;
        if (stderrOut) *stderrOut = stderrText.empty() ? "winston-grabber timeout" : ("timeout: " + stderrText);
        return false;
    }
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? (128 + WTERMSIG(st)) : -1);
    if (exitCodeOut) *exitCodeOut = code;
    if (stderrOut) *stderrOut = stderrText;
    return true;
}

bool captureSingleFrame(const std::string &shmDir, std::vector<uint8_t> *frameBuf,
                        uint32_t *fwOut, uint32_t *fhOut,
                        cockpit_vision::PixelFormat *fmtOut, std::string *errOut) {
    const std::string rawPath = shmDir + "/center.rgb";
    const char *bin = "/usr/bin/winston-grabber";

    char *primaryArgv[] = {
        const_cast<char *>(bin), const_cast<char *>("-s"), const_cast<char *>("center"),
        const_cast<char *>("-n"), const_cast<char *>("1"), const_cast<char *>(rawPath.c_str()), nullptr
    };
    char *fallbackArgv[] = {
        const_cast<char *>(bin), const_cast<char *>("--screen=center"),
        const_cast<char *>("--geometry=1920x720"), const_cast<char *>("--num-frames=1"),
        const_cast<char *>("--pipeline=rgb,file"), const_cast<char *>(rawPath.c_str()), nullptr
    };
    char *const *attempts[2] = {primaryArgv, fallbackArgv};

    std::string combinedErr;
    size_t matchedSize = 0;
    for (int a = 0; a < 2; a++) {
        ::unlink(rawPath.c_str());
        int code = 0;
        std::string stderrText;
        if (!runGrabberOnce(attempts[a], &code, &stderrText)) {
            if (!combinedErr.empty()) combinedErr += " | ";
            combinedErr += stderrText;
            continue;
        }
        struct stat fst;
        if (::stat(rawPath.c_str(), &fst) != 0 || fst.st_size <= 0) {
            ::unlink(rawPath.c_str());
            char msg[64];
            std::snprintf(msg, sizeof(msg), "exit=%d no center.rgb", code);
            if (!combinedErr.empty()) combinedErr += " | ";
            combinedErr += stderrText.empty() ? std::string(msg) : (std::string(msg) + ": " + stderrText);
            continue;
        }
        const size_t fsize = (size_t)fst.st_size;
        if (matchFrameDims(fsize, fwOut, fhOut, fmtOut)) {
            matchedSize = fsize;
            break;
        }
        ::unlink(rawPath.c_str());
        char msg[96];
        std::snprintf(msg, sizeof(msg), "exit=%d unexpected size=%llu", code, (unsigned long long)fsize);
        if (!combinedErr.empty()) combinedErr += " | ";
        combinedErr += stderrText.empty() ? std::string(msg) : (std::string(msg) + ": " + stderrText);
    }

    if (matchedSize == 0) {
        if (errOut) *errOut = combinedErr.empty() ? "capture failed" : combinedErr;
        return false;
    }

    FILE *fp = std::fopen(rawPath.c_str(), "rb");
    if (!fp) {
        ::unlink(rawPath.c_str());
        if (errOut) *errOut = "open center.rgb failed";
        return false;
    }
    if (frameBuf->size() != matchedSize) frameBuf->resize(matchedSize);
    const size_t nread = std::fread(frameBuf->data(), 1, matchedSize, fp);
    std::fclose(fp);
    ::unlink(rawPath.c_str());
    if (nread != matchedSize) {
        if (errOut) *errOut = "short read on center.rgb";
        return false;
    }
    if (errOut) errOut->clear();
    return true;
}

char dirToken(const std::string &dn) {
    if (dn == "STRAIGHT_ON") return 'S';
    if (dn == "UTURN_LEFT" || dn == "UTURN_RIGHT") return 'U';
    if (dn.find("LEFT") != std::string::npos) return 'L';
    if (dn.find("RIGHT") != std::string::npos) return 'R';
    return 0;
}

/* Convert Cockpit+ ParsedLane list into waze-on-cluster's compact vector lane
 * spec (e.g. "L*|S|SR") used by render_hud_lanes(). */
std::string buildLaneSpec(const std::vector<cockpit_vision::ParsedLane> &lanes, bool *hasUnclassified) {
    if (hasUnclassified) *hasUnclassified = false;
    std::string spec;
    size_t count = 0;
    for (const auto &pl : lanes) {
        if (count >= 7) break;
        std::string dirs;
        auto addList = [&](const std::vector<std::string> &v) {
            for (const auto &dn : v) {
                const char c = dirToken(dn);
                if (c && dirs.find(c) == std::string::npos) dirs.push_back(c);
            }
        };
        addList(pl.follows);
        addList(pl.others);
        if (dirs.empty()) {
            if (pl.glyphW > 0 && hasUnclassified) *hasUnclassified = true;
            continue;
        }
        if (!spec.empty()) spec.push_back('|');
        spec += dirs;
        if (pl.hi || !pl.follows.empty()) spec.push_back('*');
        count++;
    }
    return spec;
}

struct LaneRgbaHeader {
    uint32_t magic;
    uint32_t w;
    uint32_t h;
    uint32_t flags;
    uint64_t hash;
};

void publishInactive(const std::string &shmDir) {
    static const char kOff[] = "0\n";
    writeAtomic(shmDir + "/lane.spec", kOff, sizeof(kOff) - 1);
}

void publishLane(const std::string &shmDir, const cockpit_vision::LaneResult &lane,
                 const std::string &spec, bool hasUnclassified, uint64_t *lastRgbaHash) {
    const uint32_t iw = lane.img.w;
    const uint32_t ih = lane.img.h;
    const bool hasImg = iw > 0 && ih > 0 && lane.img.rgba.size() == (size_t)iw * ih * 4;
    if (hasImg && lane.img.hash != *lastRgbaHash) {
        LaneRgbaHeader hdr;
        hdr.magic = kLaneRgbaMagic;
        hdr.w = iw;
        hdr.h = ih;
        hdr.flags = hasUnclassified ? 1u : 0u;
        hdr.hash = lane.img.hash;
        std::vector<uint8_t> blob(sizeof(hdr) + lane.img.rgba.size());
        std::memcpy(blob.data(), &hdr, sizeof(hdr));
        std::memcpy(blob.data() + sizeof(hdr), lane.img.rgba.data(), lane.img.rgba.size());
        if (writeAtomic(shmDir + "/lane.rgba", blob.data(), blob.size()))
            *lastRgbaHash = lane.img.hash;
    }
    char meta[512];
    const std::string app = lane.appName.empty() ? "unknown" : lane.appName;
    const int n = std::snprintf(meta, sizeof(meta), "1\n%s\n%s\n%llu\n%u %u %u\n",
                                app.c_str(), spec.c_str(),
                                (unsigned long long)lane.img.hash,
                                (unsigned)iw, (unsigned)ih,
                                hasUnclassified ? 1u : 0u);
    if (n > 0) writeAtomic(shmDir + "/lane.spec", meta, (size_t)n);
}

class DormantWatcher {
public:
    explicit DormantWatcher(const std::string &dir) {
        inFd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (inFd_ >= 0) {
            wd_ = ::inotify_add_watch(inFd_, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
        }
    }
    ~DormantWatcher() {
        if (wd_ >= 0 && inFd_ >= 0) ::inotify_rm_watch(inFd_, wd_);
        if (inFd_ >= 0) ::close(inFd_);
    }
    void waitMs(int timeoutMs) {
        if (inFd_ < 0) {
            ::usleep((useconds_t)(std::max(10, timeoutMs) * 1000));
            return;
        }
        struct pollfd pfd{inFd_, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, timeoutMs);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char buf[512];
            while (::read(inFd_, buf, sizeof(buf)) > 0) {}
        }
    }
private:
    int inFd_ = -1;
    int wd_ = -1;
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

    cockpit_vision::VisionConfig cfg;
    cfg.laneEnabled = true;
    cfg.junctionEnabled = true;

    cockpit_vision::VisionPipeline pipeline;
    ControlTracker ctrlTracker;
    DormantWatcher watcher(shmDir);
    std::vector<uint8_t> frameBuf;

    bool wasActive = false;
    bool loggedGrabOk = false;
    int failStreak = 0;
    int staticStreak = 0;
    int missingCards = 0;
    bool lastCardValid = false;
    bool bridging = false;
    int64_t laneDeadline = 0;
    unsigned lastEpoch = 0;
    uint64_t framesRead = 0;
    uint64_t lastFrameFp = 0;
    uint64_t lastLaneHash = 0;
    uint64_t lastRgbaHash = 0;
    bool lastLaneActive = false;
    std::string lastSpec;
    cockpit_vision::LaneResult cachedLane;
    cockpit_vision::CardBox cachedCard;
    int64_t nextGrabAt = 0;
    int64_t lastDiagAt = 0;
    int64_t lastSnapAt = 0;
    int amapMissStreak = 0;

    auto writeCidSnap = [&](const uint8_t *frame, uint32_t fw, uint32_t fh, cockpit_vision::PixelFormat fmt) {
        const uint32_t pw = 640, ph = 240;
        std::vector<uint8_t> rgb;
        cockpit_vision::makePreviewRgb24(frame, fw, fh, fmt, pw, ph, &rgb);
        char hdr[48];
        const int hn = std::snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", pw, ph);
        if (hn <= 0 || rgb.size() != (size_t)pw * ph * 3) return;
        std::vector<uint8_t> blob((size_t)hn + rgb.size());
        std::memcpy(blob.data(), hdr, (size_t)hn);
        std::memcpy(blob.data() + hn, rgb.data(), rgb.size());
        writeAtomic(shmDir + "/diag_cid.ppm", blob.data(), blob.size());
    };

    auto writeDiag = [&](const char *grabSt, uint32_t fw, uint32_t fh, cockpit_vision::PixelFormat fmt,
                         const cockpit_vision::CardBox &card, const cockpit_vision::LaneResult &lane,
                         bool juncAct, const std::string &spec, const std::string &errStr) {
        char dline[360];
        const int n = std::snprintf(
            dline, sizeof(dline),
            "grab=%s(%ux%u %s) frames=%llu card=%d(side=%d dark=%d dash=%d box=%.0f,%.0f,%.0f,%.0f) app=%s junc=%d lane=%d spec=\"%s\" detail=%s err=%s\n",
            grabSt, (unsigned)fw, (unsigned)fh,
            fmt == cockpit_vision::PixelFormat::RGB24 ? "rgb24" : "bgra32",
            (unsigned long long)framesRead,
            card.valid ? 1 : 0, card.side, card.isDark ? 1 : 0, card.dashboard ? 1 : 0,
            card.pct.x, card.pct.y, card.pct.w, card.pct.h,
            lane.appName.empty() ? "unknown" : lane.appName.c_str(),
            juncAct ? 1 : 0, lane.active ? 1 : 0, spec.c_str(),
            (lane.detail && lane.detail[0]) ? lane.detail : "-",
            errStr.empty() ? "-" : errStr.c_str());
        if (n > 0) writeAtomic(shmDir + "/diag.txt", dline, (size_t)n);
    };

    publishInactive(shmDir);
    std::fprintf(stderr, "woc-cid-vision: ready (shm=%s, dormant 0%% CPU until active)\n", shmDir.c_str());
    std::fflush(stderr);

    while (!gStop) {
        const int64_t now = nowMs();
        const ControlState ctrl = readControl(shmDir, now, &ctrlTracker);
        if (ctrl.epoch != lastEpoch) {
            pipeline.advanceTurn();
            lastEpoch = ctrl.epoch;
            lastFrameFp = 0;
            laneDeadline = 0;
            bridging = false;
            nextGrabAt = 0;
        }

        if (!ctrl.active) {
            if (wasActive || !frameBuf.empty()) {
                wasActive = false;
                failStreak = 0;
                staticStreak = 0;
                missingCards = 0;
                lastCardValid = false;
                bridging = false;
                laneDeadline = 0;
                lastFrameFp = 0;
                lastLaneHash = 0;
                lastRgbaHash = 0;
                lastLaneActive = false;
                lastSpec.clear();
                cachedLane = cockpit_vision::LaneResult();
                cachedCard = cockpit_vision::CardBox();
                nextGrabAt = 0;
                pipeline.reset();
                std::vector<uint8_t>().swap(frameBuf);
                publishInactive(shmDir);
                std::fprintf(stderr, "woc-cid-vision: dormant (0%% CPU)\n");
                std::fflush(stderr);
            }
            watcher.waitMs(30000);
            continue;
        }

        if (!wasActive) {
            wasActive = true;
            pipeline.reset();
            lastFrameFp = 0;
            missingCards = 0;
            lastCardValid = false;
            bridging = false;
            laneDeadline = 0;
            nextGrabAt = 0;
            lastDiagAt = 0;
            std::fprintf(stderr, "woc-cid-vision: active (watching center display for Amap/CarPlay lane bar)\n");
            std::fflush(stderr);
        }

        if (now < nextGrabAt) {
            const int waitMs = (int)std::min<int64_t>(nextGrabAt - now, 200);
            watcher.waitMs(std::max(10, waitMs));
            continue;
        }

        uint32_t fw = 0, fh = 0;
        cockpit_vision::PixelFormat fmt = cockpit_vision::PixelFormat::BGRA32;
        std::string err;
        if (!captureSingleFrame(shmDir, &frameBuf, &fw, &fh, &fmt, &err)) {
            failStreak++;
            pipeline.reset();
            laneDeadline = 0;
            lastFrameFp = 0;
            const int backoff = std::min(3000, 500 * failStreak);
            if (failStreak == 1 || failStreak == 5 || (failStreak % 20) == 0) {
                writeDiag("err", 0, 0, fmt, cockpit_vision::CardBox(), cockpit_vision::LaneResult(), false, "", err);
                std::fprintf(stderr, "woc-cid-vision: grab failed (#%d, backoff %dms): %s\n",
                             failStreak, backoff, err.c_str());
                std::fflush(stderr);
            }
            nextGrabAt = nowMs() + backoff;
            continue;
        }

        failStreak = 0;
        framesRead++;
        const int64_t afterGrab = nowMs();
        if (!loggedGrabOk) {
            loggedGrabOk = true;
            std::fprintf(stderr, "woc-cid-vision: first center grab ok (%ux%u %s)\n",
                         fw, fh, fmt == cockpit_vision::PixelFormat::RGB24 ? "rgb24" : "bgra32");
            std::fflush(stderr);
        }

        const uint64_t fp = computeRegionFingerprint(frameBuf.data(), fw, fh, fmt);
        const bool fpUnchanged = (framesRead > 1 && fp != 0 && fp == lastFrameFp);
        lastFrameFp = fp;

        if (fpUnchanged && lastCardValid && cachedLane.active && !pipeline.needsConfirmation() && !bridging) {
            staticStreak++;
            laneDeadline = afterGrab + 1500;
            nextGrabAt = afterGrab + kGrabStaticMs;
            continue;
        }
        staticStreak = 0;

        cockpit_vision::LaneResult lane;
        cockpit_vision::JunctionResult junc;
        cockpit_vision::CardBox card;
        int side = 0;
        pipeline.processFrame(frameBuf.data(), fw, fh, fmt, cfg, true, true, &lane, &junc, &side, &card);

        const bool wasBridging = bridging;
        bridging = false;
        if (lane.active && !pipeline.needsConfirmation()) {
            laneDeadline = afterGrab + 1500;
        } else if (!lane.active && !junc.media && cachedLane.active &&
                   afterGrab < laneDeadline && lane.appName != "google" &&
                   (wasBridging || !card.valid || card.dashboard != cachedCard.dashboard ||
                    pipeline.needsConfirmation() || lane.appName == "unknown")) {
            bridging = true;
            lane = cachedLane;
        } else if (!lane.active) {
            laneDeadline = 0;
        }
        cachedLane = lane;
        cachedCard = card;
        lastCardValid = card.valid || lane.active || junc.active;
        if (lastCardValid || lane.appName != "unknown" || pipeline.needsConfirmation())
            missingCards = 0;
        else if (++missingCards == 3)
            pipeline.reset();

        const bool isNativeLaneApp = (lane.appName == "baidu" || lane.appName == "google");
        std::string curSpec;
        if (lane.active && !isNativeLaneApp) {
            bool hasUnclassified = false;
            curSpec = buildLaneSpec(lane.lanes, &hasUnclassified);
            if (!lastLaneActive || lane.img.hash != lastLaneHash || curSpec != lastSpec) {
                lastLaneActive = true;
                lastLaneHash = lane.img.hash;
                lastSpec = curSpec;
                publishLane(shmDir, lane, curSpec, hasUnclassified, &lastRgbaHash);
                writeDiag("ok", fw, fh, fmt, card, lane, junc.active, curSpec, "");
                lastDiagAt = afterGrab;
                std::fprintf(stderr, "woc-cid-vision: lane active app=%s roi=%s %ux%u spec=\"%s\" unclass=%d\n",
                             lane.appName.c_str(), lane.roiName.c_str(),
                             lane.img.w, lane.img.h, curSpec.c_str(), hasUnclassified ? 1 : 0);
                std::fflush(stderr);
            }
        } else if (lastLaneActive) {
            lastLaneActive = false;
            lastLaneHash = 0;
            lastSpec.clear();
            publishInactive(shmDir);
            writeDiag("ok", fw, fh, fmt, card, lane, junc.active, "", "");
            lastDiagAt = afterGrab;
            std::fprintf(stderr, "woc-cid-vision: lane cleared\n");
            std::fflush(stderr);
        }

        if (lastDiagAt == 0 || afterGrab - lastDiagAt >= 4000) {
            writeDiag("ok", fw, fh, fmt, card, lane, junc.active, curSpec, "");
            lastDiagAt = afterGrab;
        }
        if (lane.appName == "amap" && !lane.active) {
            amapMissStreak++;
            if (amapMissStreak == 8 && (lastSnapAt == 0 || afterGrab - lastSnapAt >= 300000)) {
                writeCidSnap(frameBuf.data(), fw, fh, fmt);
                lastSnapAt = afterGrab;
            }
        } else {
            amapMissStreak = 0;
        }

        const int delay = isNativeLaneApp ? 2000
                          : (bridging || pipeline.needsConfirmation()) ? 180
                          : (lastCardValid ? kGrabChangingMs : kGrabNoCardMs);
        nextGrabAt = afterGrab + delay;
    }

    publishInactive(shmDir);
    return 0;
}
