// SPDX-License-Identifier: GPL-3.0-or-later
// Client side inside waze-on-cluster for woc-cid-vision (/dev/shm/woc-vision).
// Writes control.json on demand while navigating on HUD with lane guidance
// enabled and no native iAP2/SOMEIP lanes; reads lane.spec + lane.rgba only
// when mtime changes.
#ifndef WOC_CID_VISION_CLIENT_H
#define WOC_CID_VISION_CLIENT_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "log.h"
#include "map_feeds.h"

namespace woc {

class CidVisionClient {
public:
    explicit CidVisionClient(std::string dir = "/dev/shm/woc-vision")
        : dir_(std::move(dir)) {}

    void tick(int64_t now_ms, bool want_active, const std::string &turn_key, MapFeeds *feeds) {
        if (!feeds)
            return;
        if (turn_key != last_turn_key_) {
            last_turn_key_ = turn_key;
            if (!turn_key.empty())
                epoch_++;
            last_ctrl_ms_ = 0;
        }
        /* Push control.json immediately on active/inactive change, and refresh
         * every 2500 ms while active to feed woc-cid-vision's 15 s dead-man timer. */
        const bool state_changed = (want_active != last_want_);
        if (state_changed || (want_active && (last_ctrl_ms_ == 0 || now_ms - last_ctrl_ms_ >= 2500))) {
            last_want_ = want_active;
            last_ctrl_ms_ = now_ms;
            write_control(want_active, epoch_);
            if (state_changed) {
                log_info("guidance: CID vision %s", want_active ? "requested (waiting for Amap lane bar)" : "paused");
                /* Reset cached stat so re-entering navigation always reads fresh lane.spec */
                last_spec_sec_ = 0;
                last_spec_nsec_ = -1;
                last_spec_size_ = -1;
                if (want_active && last_paused_ms_ > 0 && now_ms - last_paused_ms_ >= 15000) {
                    diag_logs_ = 0;
                    last_diag_str_.clear();
                } else if (!want_active) {
                    last_paused_ms_ = now_ms;
                }
            }
            if (!want_active) {
                if (had_lane_) {
                    had_lane_ = false;
                    last_hash_ = 0;
                    last_spec_.clear();
                    feeds->set_vision_lanes("", nullptr, 0, 0, false);
                }
                return;
            }
        }
        if (!want_active)
            return;

        if (now_ms - last_poll_ms_ < 200)
            return;
        last_poll_ms_ = now_ms;

        /* Rate-limited diagnostic relay from woc-cid-vision/diag.txt into waze-on-cluster.log */
        if (diag_logs_ < 60 && (last_diag_log_ms_ == 0 || now_ms - last_diag_log_ms_ >= 10000)) {
            FILE *dfp = std::fopen((dir_ + "/diag.txt").c_str(), "rb");
            if (dfp) {
                char dbuf[384];
                const size_t dn = std::fread(dbuf, 1, sizeof(dbuf) - 1, dfp);
                std::fclose(dfp);
                while (dn > 0 && (dbuf[dn - 1] == '\n' || dbuf[dn - 1] == '\r'))
                    break;
                dbuf[dn] = '\0';
                std::string dstr(dbuf);
                while (!dstr.empty() && (dstr.back() == '\n' || dstr.back() == '\r'))
                    dstr.pop_back();
                if (!dstr.empty() && dstr != last_diag_str_) {
                    last_diag_str_ = dstr;
                    last_diag_log_ms_ = now_ms;
                    diag_logs_++;
                    log_info("guidance: CID vision diag: %s", dstr.c_str());
                }
            }
        }

        const std::string spec_path = dir_ + "/lane.spec";
        struct stat st;
        if (::stat(spec_path.c_str(), &st) != 0)
            return;
        if (st.st_mtim.tv_sec == last_spec_sec_ && st.st_mtim.tv_nsec == last_spec_nsec_ &&
            st.st_size == last_spec_size_)
            return;
        last_spec_sec_ = st.st_mtim.tv_sec;
        last_spec_nsec_ = st.st_mtim.tv_nsec;
        last_spec_size_ = st.st_size;

        FILE *fp = std::fopen(spec_path.c_str(), "rb");
        if (!fp)
            return;
        char buf[512];
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
        std::fclose(fp);
        buf[n] = '\0';

        /* Format:
         * line 0: "0" or "1"
         * line 1: appName
         * line 2: vector lane spec (e.g. "L*|S|SR")
         * line 3: hash (u64)
         * line 4: w h unclass
         */
        std::vector<std::string> lines;
        const char *p = buf;
        while (*p) {
            const char *nl = std::strchr(p, '\n');
            if (!nl) {
                lines.emplace_back(p);
                break;
            }
            lines.emplace_back(p, (size_t)(nl - p));
            p = nl + 1;
        }
        if (lines.empty() || lines[0] != "1") {
            if (had_lane_) {
                had_lane_ = false;
                last_hash_ = 0;
                last_spec_.clear();
                feeds->set_vision_lanes("", nullptr, 0, 0, false);
            }
            return;
        }

        const std::string app = lines.size() > 1 ? lines[1] : "";
        const std::string spec = lines.size() > 2 ? lines[2] : "";
        const uint64_t hash = lines.size() > 3 ? std::strtoull(lines[3].c_str(), nullptr, 10) : 0;
        unsigned rw = 0, rh = 0, unclass = 0;
        if (lines.size() > 4)
            std::sscanf(lines[4].c_str(), "%u %u %u", &rw, &rh, &unclass);

        if (hash != 0 && hash != last_rgba_hash_ && rw > 0 && rh > 0 && rw <= 1024 && rh <= 256) {
            if (read_rgba(dir_ + "/lane.rgba", hash)) {
                last_rgba_hash_ = hash;
            }
        }

        const bool have_img = !raw_rgba_.empty() && raw_w_ > 0 && raw_h_ > 0;
        if (spec.empty() && !have_img) {
            if (had_lane_) {
                had_lane_ = false;
                last_hash_ = 0;
                last_spec_.clear();
                feeds->set_vision_lanes("", nullptr, 0, 0, false);
            }
            return;
        }

        if (!had_lane_ || hash != last_hash_ || spec != last_spec_) {
            had_lane_ = true;
            last_hash_ = hash;
            last_spec_ = spec;
            feeds->set_vision_lanes(spec, have_img ? &raw_rgba_ : nullptr, raw_w_, raw_h_, unclass != 0);
            log_info("guidance: CID vision lanes (%s) spec=\"%s\" raw=%ux%u unclass=%u",
                     app.c_str(), spec.c_str(), raw_w_, raw_h_, unclass);
        }
    }

private:
    struct LaneRgbaHeader {
        uint32_t magic;
        uint32_t w;
        uint32_t h;
        uint32_t flags;
        uint64_t hash;
    };

    void write_control(bool active, unsigned epoch) {
        ::mkdir(dir_.c_str(), 0777);
        const std::string tmp = dir_ + "/control.json.tmp";
        const std::string dst = dir_ + "/control.json";
        char body[96];
        const int n = std::snprintf(body, sizeof(body), "{\"active\":%s,\"epoch\":%u}\n",
                                    active ? "true" : "false", epoch);
        if (n <= 0) return;
        FILE *fp = std::fopen(tmp.c_str(), "wb");
        if (!fp) return;
        const size_t w = std::fwrite(body, 1, (size_t)n, fp);
        std::fclose(fp);
        if (w == (size_t)n) {
            ::chmod(tmp.c_str(), 0666);
            ::rename(tmp.c_str(), dst.c_str());
        } else {
            ::unlink(tmp.c_str());
        }
    }

    bool read_rgba(const std::string &path, uint64_t expected_hash) {
        FILE *fp = std::fopen(path.c_str(), "rb");
        if (!fp) return false;
        LaneRgbaHeader hdr;
        if (std::fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
            hdr.magic != 0x4E4C4357u || hdr.w == 0 || hdr.h == 0 || hdr.w > 1024 || hdr.h > 256 ||
            (expected_hash != 0 && hdr.hash != expected_hash)) {
            std::fclose(fp);
            return false;
        }
        const size_t need = (size_t)hdr.w * hdr.h * 4;
        std::vector<uint8_t> tmp(need);
        const size_t got = std::fread(tmp.data(), 1, need, fp);
        std::fclose(fp);
        if (got != need) return false;
        raw_rgba_.swap(tmp);
        raw_w_ = hdr.w;
        raw_h_ = hdr.h;
        return true;
    }

    std::string dir_;
    bool last_want_ = false;
    int64_t last_ctrl_ms_ = 0;
    int64_t last_poll_ms_ = 0;
    unsigned epoch_ = 0;
    std::string last_turn_key_;
    time_t last_spec_sec_ = 0;
    long last_spec_nsec_ = -1;
    off_t last_spec_size_ = -1;
    bool had_lane_ = false;
    uint64_t last_hash_ = 0;
    uint64_t last_rgba_hash_ = 0;
    std::string last_spec_;
    std::vector<uint8_t> raw_rgba_;
    unsigned raw_w_ = 0, raw_h_ = 0;
    int64_t last_diag_log_ms_ = 0;
    int64_t last_paused_ms_ = 0;
    unsigned diag_logs_ = 0;
    std::string last_diag_str_;
};

}  // namespace woc

#endif
