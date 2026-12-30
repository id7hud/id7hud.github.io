// SPDX-License-Identifier: GPL-3.0-or-later
#include "guidance_hook.h"

#include <cstdlib>
#include <cstring>

#include "log.h"
#include "route_box.h"

namespace woc {

namespace {

/* At most this many CarPlay manoeuvres kept by index, and in a list. */
const size_t kMaxManeuvers = 256, kMaxList = 64;

struct Reader {
    const uint8_t *p;
    size_t n, at;
    bool bad;

    bool take(size_t k) { if (bad || k > n - at) { bad = true; return false; } return true; }
    uint8_t u8() { if (!take(1)) return 0; return p[at++]; }
    uint16_t u16() { if (!take(2)) return 0; uint16_t v = (uint16_t)(p[at] | p[at + 1] << 8); at += 2; return v; }
    uint32_t u32()
    {
        if (!take(4))
            return 0;
        uint32_t v = (uint32_t)p[at] | (uint32_t)p[at + 1] << 8 | (uint32_t)p[at + 2] << 16 | (uint32_t)p[at + 3] << 24;
        at += 4;
        return v;
    }
    std::string str()
    {
        const uint16_t k = u16();
        if (k > 255 || !take(k))
            return bad = true, std::string();
        std::string s(reinterpret_cast<const char *>(p + at), k);
        at += k;
        return s;
    }
};

uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3]; }

bool blank(const std::string &s) { return s.find_first_not_of(' ') == std::string::npos; }

/* iAP2 ManeuverType */
enum {
    kNoTurn = 0, kLeft = 1, kRight = 2, kStraight = 3, kUTurn = 4, kFollowRoad = 5, kEnterRoundabout = 6,
    kExitRoundabout = 7, kOffRamp = 8, kOnRamp = 9, kArriveEndOfNavigation = 10, kStartRoute = 11,
    kArrive = 12, kKeepLeft = 13, kKeepRight = 14, kEnterFerry = 15, kExitFerry = 16, kChangeFerry = 17,
    kStartRouteWithUTurn = 18, kUTurnAtRoundabout = 19, kLeftAtEnd = 20, kRightAtEnd = 21, kOffRampLeft = 22,
    kOffRampRight = 23, kArriveLeft = 24, kArriveRight = 25, kUTurnWhenPossible = 26, kArriveEndOfDirections = 27,
    kRoundaboutExit1 = 28, kRoundaboutExit19 = 46, kSharpLeft = 47, kSharpRight = 48, kSlightLeft = 49,
    kSlightRight = 50, kChangeHighway = 51, kChangeHighwayLeft = 52, kChangeHighwayRight = 53,
};

const uint16_t kHasType = 1, kHasRoad = 2, kHasDescription = 4, kHasDistanceText = 16, kHasUnits = 32, kHasSide = 64,
               kHasExitAngle = 256;
const uint16_t kUpdateState = 1, kUpdateDistance = 4, kUpdateDistanceText = 8, kUpdateUnits = 16, kUpdateList = 128;

}  // namespace

static std::string to_hex(const uint8_t *d, size_t n)
{
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        out.push_back(kHex[d[i] >> 4]);
        out.push_back(kHex[d[i] & 15]);
    }
    return out;
}

static char angle_to_dir(int16_t a)
{
    if (a <= -150 || a >= 150) return 'U';
    if (a <= -30) return 'L';
    if (a >= 30) return 'R';
    return 'S';
}

bool decode_hook(const uint8_t *p, size_t n, int *kind, CarPlayUpdate *u, CarPlayManeuver *m, SomeipCall *c,
                 CarPlayLaneRaw *l, CarPlayUpdateTail *t)
{
    *kind = 0;
    if (!p || n < 8 || std::memcmp(p, "WOCG", 4) != 0 || p[4] != 1 || p[6] || p[7])
        return false;
    Reader r{p, n, 8, false};
    const int k = p[5];
    if (k == kHookCarPlayUpdate) {
        CarPlayUpdate v;
        v.fields = r.u16();
        v.state = r.u8();
        v.maneuver_state = r.u8();
        v.distance = r.u32();
        v.units = r.u8();
        v.count = r.u16();
        v.distance_text = r.str();
        v.road = r.str();
        const uint16_t len = r.u16();
        if (len > kMaxList)
            return false;
        for (uint16_t i = 0; i < len && !r.bad; i++)
            v.list.push_back(r.u16());
        if (r.bad || r.at != n)
            return false;
        *u = v;
    } else if (k == kHookCarPlayManeuver) {
        CarPlayManeuver v;
        v.fields = r.u16();
        v.index = r.u16();
        v.type = r.u8();
        v.side = r.u8();
        v.junction = r.u8();
        v.exit_angle = (int16_t)r.u16();
        v.distance = r.u32();
        v.units = r.u8();
        v.distance_text = r.str();
        v.road = r.str();
        v.description = r.str();
        const uint8_t len = r.u8();
        if (len > 16)
            return false;
        for (uint8_t i = 0; i < len && !r.bad; i++)
            v.angles.push_back((int16_t)r.u16());
        if (r.bad || r.at != n)
            return false;
        *m = v;
    } else if (k == kHookSomeip) {
        SomeipCall v;
        v.method = r.u16();
        v.version = r.u8();
        r.u8();
        const uint32_t len = r.u32();
        if (r.bad || len != n - r.at)
            return false;
        v.payload.assign(p + r.at, p + n);
        *c = v;
    } else if (k == kHookCarPlayLaneRaw) {
        CarPlayLaneRaw v;
        const uint16_t hlen = r.u16();
        if (hlen > 256 || !r.take(hlen))
            return false;
        v.head.assign(p + r.at, p + r.at + hlen);
        r.at += hlen;
        v.arr_off = r.u16();
        v.arr_count = r.u16();
        const uint16_t alen = r.u16();
        if (alen > 1024 || !r.take(alen))
            return false;
        v.arr.assign(p + r.at, p + r.at + alen);
        r.at += alen;
        const uint8_t nsub = r.u8();
        if (nsub > 12)
            return false;
        for (uint8_t i = 0; i < nsub && !r.bad; i++) {
            CarPlayLaneSub sub;
            sub.off = r.u16();
            const uint8_t na = r.u8();
            if (na > 8)
                return false;
            for (uint8_t j = 0; j < na && !r.bad; j++)
                sub.angles.push_back((int16_t)r.u16());
            v.subs.push_back(sub);
        }
        if (r.bad || r.at != n)
            return false;
        if (l) *l = v;
    } else if (k == kHookCarPlayUpdateTail) {
        CarPlayUpdateTail v;
        const size_t rem = n - r.at;
        if (rem == 0 || rem > 128)
            return false;
        v.bytes.assign(p + r.at, p + n);
        if (t) *t = v;
    } else {
        return false;
    }
    *kind = k;
    return true;
}

std::string decode_carplay_lanes(const CarPlayLaneRaw &raw)
{
    if (raw.arr.empty())
        return std::string();

    /* Verified Cinemo iAP2 32-byte per-lane element layout (captured live on
     * BMW MGU carplay 22.28.3):
     *   +0x00 u16 laneIndex (0..cnt-1)
     *   +0x04 u32 laneStatus (0=NotGood, 1=Good, 2=Preferred)
     *   +0x08 u64 angleCount, +0x10 const int16_t *angles (captured in raw.subs at off = i*32+8)
     *   +0x18 u8  hasAngleHighlight (0/1), +0x1a i16 laneAngleHighlight (-180..180)
     * Note: Preferred straight lanes often have angleCount==0 and ONLY carry
     * their 0-degree direction in laneAngleHighlight (+0x18/+0x1a). */
    const size_t cnt = raw.arr_count > 7 ? 7 : (size_t)raw.arr_count;
    bool cinemo32 = cnt >= 1 && raw.arr.size() >= cnt * 32;
    if (cinemo32) {
        for (size_t i = 0; i < cnt; i++) {
            const size_t base = i * 32;
            const uint16_t idx = (uint16_t)(raw.arr[base] | (raw.arr[base + 1] << 8));
            const uint32_t st = (uint32_t)raw.arr[base + 4] | ((uint32_t)raw.arr[base + 5] << 8) |
                                ((uint32_t)raw.arr[base + 6] << 16) | ((uint32_t)raw.arr[base + 7] << 24);
            if (idx != i || st > 2 || raw.arr[base + 0x18] > 1) {
                cinemo32 = false;
                break;
            }
        }
    }

    if (cinemo32) {
        std::string spec;
        for (size_t i = 0; i < cnt; i++) {
            const size_t base = i * 32;
            const uint32_t st = (uint32_t)raw.arr[base + 4];
            const bool has_hl = raw.arr[base + 0x18] == 1;
            const int16_t hl_ang = (int16_t)(raw.arr[base + 0x1a] | (raw.arr[base + 0x1b] << 8));
            std::string dirs;
            for (const CarPlayLaneSub &sub : raw.subs) {
                if ((size_t)sub.off == base + 8) {
                    for (int16_t ang : sub.angles) {
                        const char d = angle_to_dir(ang);
                        if (dirs.find(d) == std::string::npos)
                            dirs.push_back(d);
                    }
                    break;
                }
            }
            if (has_hl && hl_ang >= -180 && hl_ang <= 180) {
                const char d = angle_to_dir(hl_ang);
                if (dirs.find(d) == std::string::npos)
                    dirs.push_back(d);
            }
            if (dirs.empty())
                continue;
            const bool recommended = (st == 2) || has_hl;
            if (!spec.empty())
                spec.push_back('|');
            spec += dirs;
            if (recommended)
                spec.push_back('*');
        }
        return spec;
    }

    /* Generic fallback for any future Cinemo struct stride */
    if (raw.subs.empty())
        return std::string();
    const size_t n = raw.subs.size() > 7 ? 7 : raw.subs.size();
    size_t stride = 32;
    if (n >= 2 && raw.subs[1].off > raw.subs[0].off)
        stride = (size_t)(raw.subs[1].off - raw.subs[0].off);
    if (stride < 16 || stride > 128)
        stride = 32;

    std::string spec;
    for (size_t i = 0; i < n; i++) {
        const CarPlayLaneSub &sub = raw.subs[i];
        std::string dirs;
        for (int16_t ang : sub.angles) {
            const char d = angle_to_dir(ang);
            if (dirs.find(d) == std::string::npos)
                dirs.push_back(d);
        }
        if (dirs.empty())
            continue;
        bool recommended = false;
        const size_t after = (size_t)sub.off + 16;
        const size_t end = (i + 1 < n && raw.subs[i + 1].off > after)
                               ? (size_t)raw.subs[i + 1].off
                               : std::min(raw.arr.size(), (size_t)sub.off + stride);
        for (size_t o = after; o + 4 <= end; o += 2) {
            if (raw.arr[o] == 1 && raw.arr[o + 1] == 0) {
                const int16_t hl = (int16_t)(raw.arr[o + 2] | (raw.arr[o + 3] << 8));
                if (hl >= -180 && hl <= 180) {
                    recommended = true;
                    break;
                }
            }
        }
        if (!spec.empty())
            spec.push_back('|');
        spec += dirs;
        if (recommended)
            spec.push_back('*');
    }
    return spec;
}

std::string carplay_distance(const std::string &text, uint8_t units)
{
    if (blank(text))
        return std::string();
    static const char *const names[] = {"km", "mi", "m", "yd", "ft"};
    return units < 5 ? road_text(text) + " " + names[units] : road_text(text);
}

Maneuver carplay_maneuver(const CarPlayManeuver &c)
{
    Maneuver m;
    const bool left_traffic = (c.fields & kHasSide) && c.side == 1;
    switch (c.type) {
    case kNoTurn:
    case kStraight:
    case kFollowRoad:
    case kEnterRoundabout:
    case kExitRoundabout:
    case kStartRoute: m.kind = Maneuver::Straight; break;
    case kLeft:
    case kLeftAtEnd: m.kind = Maneuver::Left; break;
    case kRight:
    case kRightAtEnd: m.kind = Maneuver::Right; break;
    case kSharpLeft: m.kind = Maneuver::SharpLeft; break;
    case kSharpRight: m.kind = Maneuver::SharpRight; break;
    case kSlightLeft: m.kind = Maneuver::SlightLeft; break;
    case kSlightRight: m.kind = Maneuver::SlightRight; break;
    case kUTurn:
    case kStartRouteWithUTurn:
    case kUTurnWhenPossible: m.kind = left_traffic ? Maneuver::UTurnRight : Maneuver::UTurn; break;
    case kKeepLeft:
    case kChangeHighwayLeft: m.kind = Maneuver::KeepLeft; break;
    case kKeepRight:
    case kChangeHighwayRight: m.kind = Maneuver::KeepRight; break;
    case kOffRampLeft: m.kind = Maneuver::ExitLeft; break;
    case kOffRampRight: m.kind = Maneuver::ExitRight; break;
    case kOffRamp: m.kind = left_traffic ? Maneuver::ExitLeft : Maneuver::ExitRight; break;
    case kArriveEndOfNavigation:
    case kArrive:
    case kArriveEndOfDirections: m.kind = Maneuver::Arrive; break;
    case kArriveLeft: m.kind = Maneuver::ArriveLeft; break;
    case kArriveRight: m.kind = Maneuver::ArriveRight; break;
    default:
        if (c.type == kUTurnAtRoundabout || (c.type >= kRoundaboutExit1 && c.type <= kRoundaboutExit19)) {
            /* drawn anticlockwise: where traffic keeps right only */
            if (left_traffic) {
                m.kind = Maneuver::Other;
            } else if (c.fields & kHasExitAngle) {
                int a = c.exit_angle % 360;
                a = a > 180 ? a - 360 : a <= -180 ? a + 360 : a;
                m.kind = Maneuver::Roundabout;
                m.exit_deg = a;
            } else if (c.type == kUTurnAtRoundabout) {
                m.kind = Maneuver::Roundabout;
                m.exit_deg = 180;
            } else {
                m.kind = Maneuver::Other;
            }
        } else {
            m.kind = Maneuver::Other;   /* on and off ferries, motorway entries, a change of motorway */
        }
    }
    if (!(c.fields & kHasType))
        m.kind = Maneuver::Other;
    const std::string road = (c.fields & kHasRoad) && !blank(c.road) ? c.road : (c.fields & kHasDescription) ? c.description : "";
    m.road = road_text(road);
    if (c.fields & kHasDistanceText)
        m.distance = carplay_distance(c.distance_text, (c.fields & kHasUnits) ? c.units : 0xFF);
    return m;
}

bool PhoneGuidance::on_datagram(const uint8_t *p, size_t n, int pid, int64_t now)
{
    int kind = 0;
    CarPlayUpdate u;
    CarPlayManeuver m;
    SomeipCall c;
    CarPlayLaneRaw l;
    CarPlayUpdateTail t;
    if (!decode_hook(p, n, &kind, &u, &m, &c, &l, &t))
        return false;
    if (kind == kHookCarPlayLaneRaw) {
        State &s = src_[CarPlay];
        s.pid = pid;
        s.at = now;
        const std::string decoded = decode_carplay_lanes(l);
        if (decoded != carplay_lanes_) {
            carplay_lanes_ = decoded;
            carplay_lanes_at_ = now;
            rebuild_carplay();
        } else if (!decoded.empty()) {
            carplay_lanes_at_ = now;
        }
        /* Rate-limited diagnostic dump so we can verify exact CarPlay lane
         * struct offsets on any Cinemo build without spamming the log. */
        const std::string sig = to_hex(l.head.data(), std::min<size_t>(l.head.size(), 48)) + "|" + decoded;
        if (lane_logs_ < 30 && sig != last_lane_hex_ && (now - last_lane_log_ms_ >= 2000 || lane_logs_ < 3)) {
            last_lane_hex_ = sig;
            last_lane_log_ms_ = now;
            lane_logs_++;
            std::string ang_summary;
            for (size_t i = 0; i < l.subs.size(); i++) {
                if (i) ang_summary += "; ";
                ang_summary += "@" + std::to_string(l.subs[i].off) + "[";
                for (size_t j = 0; j < l.subs[i].angles.size(); j++) {
                    if (j) ang_summary += ",";
                    ang_summary += std::to_string(l.subs[i].angles[j]);
                }
                ang_summary += "]";
            }
            log_info("guidance: CarPlay lane_raw #%u head(%zu)=%s arr_off=0x%x cnt=%u arr(%zu)=%s subs(%zu)=%s -> \"%s\"",
                     lane_logs_, l.head.size(), to_hex(l.head.data(), std::min<size_t>(l.head.size(), 64)).c_str(),
                     (unsigned)l.arr_off, (unsigned)l.arr_count, l.arr.size(),
                     to_hex(l.arr.data(), std::min<size_t>(l.arr.size(), 128)).c_str(),
                     l.subs.size(), ang_summary.c_str(), decoded.c_str());
        }
        return true;
    }
    if (kind == kHookCarPlayUpdateTail) {
        const std::string th = to_hex(t.bytes.data(), t.bytes.size());
        if (tail_logs_ < 15 && th != last_tail_hex_) {
            last_tail_hex_ = th;
            tail_logs_++;
            log_info("guidance: CarPlay update_tail #%u (%zu B): %s", tail_logs_, t.bytes.size(), th.c_str());
        }
        return true;
    }
    if (kind == kHookCarPlayUpdate || kind == kHookCarPlayManeuver) {
        State &s = src_[CarPlay];
        if (s.pid != pid) {   /* another carplay: nothing of the last one's */
            maneuvers_.clear();
            update_ = CarPlayUpdate();
            carplay_lanes_.clear();
            carplay_lanes_at_ = 0;
        }
        s.pid = pid;
        s.at = now;
        if (kind == kHookCarPlayUpdate) {
            /* fields an update leaves out keep their last value */
            const uint16_t prev_front = update_.list.empty() ? 0xFFFFu : update_.list.front();
            if (u.fields & kUpdateState)
                update_.state = u.state;
            if (u.fields & kUpdateDistance)
                update_.distance = u.distance;
            if (u.fields & kUpdateDistanceText)
                update_.distance_text = u.distance_text;
            if (u.fields & kUpdateUnits)
                update_.units = u.units;
            if (u.fields & kUpdateList)
                update_.list = u.list;
            update_.fields |= u.fields;
            if (update_.state == 0 || update_.state == 2) {   /* no route, or arrived */
                maneuvers_.clear();
                carplay_lanes_.clear();
            } else if (!update_.list.empty() && update_.list.front() != prev_front &&
                       (now - carplay_lanes_at_ > 1500)) {
                /* Cleared when advancing to a new manoeuvre unless freshly updated */
                carplay_lanes_.clear();
            }
        } else if (maneuvers_.size() < kMaxManeuvers || maneuvers_.count(m.index)) {
            maneuvers_[m.index] = m;
        }
        s.guiding = (update_.fields & kUpdateState) && update_.state != 0 && update_.state != 2;
        rebuild_carplay();
        return true;
    }
    State &s = src_[AndroidAuto];
    if (s.pid != pid)
        s = State();
    s.pid = pid;
    s.at = now;
    if (c.method == 9) {   /* setGuidanceState: u32 the state (0 inactive), u32 the provider */
        if (c.payload.size() >= 4 && be32(c.payload.data()) == 0) {
            s.guiding = false;
            s.list.clear();
        }
    } else if (c.method == 11 || c.method == 13) {
        std::vector<RouteBoxEvent> events;
        if (parse_event_list(c.payload.data(), c.payload.size(), &events)) {
            s.list.clear();
            for (const RouteBoxEvent &e : events) {
                const Maneuver x = event_maneuver(e);
                if (x.kind != Maneuver::None)
                    s.list.push_back(x);
            }
            s.guiding = true;
        }
    }
    return true;
}

void PhoneGuidance::rebuild_carplay()
{
    State &s = src_[CarPlay];
    s.list.clear();
    if (!s.guiding)
        return;
    for (size_t i = 0; i < update_.list.size(); i++) {
        const auto it = maneuvers_.find(update_.list[i]);
        if (it == maneuvers_.end())
            break;   /* not described yet: the list ends before it */
        Maneuver m = carplay_maneuver(it->second);
        if (i == 0) {
            m.distance = (update_.fields & kUpdateDistanceText)
                             ? carplay_distance(update_.distance_text, (update_.fields & kUpdateUnits) ? update_.units : 0xFF)
                             : std::string();
            if (update_.fields & kUpdateDistance)
                m.distance_m = (int)update_.distance;
            else
                m.distance_m = parse_distance_metres(m.distance);
            if (!carplay_lanes_.empty())
                m.lanes = carplay_lanes_;
        }
        s.list.push_back(m);
    }
}

int PhoneGuidance::pick(int provider) const
{
    if (provider == 1)
        return active(CarPlay) ? CarPlay : -1;
    if (provider == 2)
        return active(AndroidAuto) ? AndroidAuto : -1;
    return -1;
}

}  // namespace woc
