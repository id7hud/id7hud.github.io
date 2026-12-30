// SPDX-License-Identifier: GPL-3.0-or-later
#include "turn_card.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "card_font.h"

namespace woc {

namespace {

const float kPi = 3.14159265f;

struct Canvas {
    std::vector<uint8_t> *px;
    unsigned h, w;   /* kTurnCardH or kTurnCardCompactH rows, render_turn_card's width */

    /* colour over what is there, at coverage a (0-1). */
    void blend(int x, int y, uint8_t r, uint8_t g, uint8_t b, float a)
    {
        if (x < 0 || y < 0 || x >= (int)w || y >= (int)h || a <= 0)
            return;
        if (a > 1)
            a = 1;
        uint8_t *p = &(*px)[((size_t)y * w + x) * 4];
        const float da = p[3] / 255.0f, oa = a + da * (1 - a);
        const uint8_t c[3] = {r, g, b};
        for (int i = 0; i < 3; i++)
            p[i] = (uint8_t)std::lround((c[i] * a + p[i] * da * (1 - a)) / oa);
        p[3] = (uint8_t)std::lround(oa * 255);
    }
};

struct Pt {
    float x, y;
};

float dist(Pt a, Pt b)
{
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y));
}

float seg_dist(float px, float py, Pt a, Pt b)
{
    const float vx = b.x - a.x, vy = b.y - a.y, wx = px - a.x, wy = py - a.y;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 0 ? (wx * vx + wy * vy) / len2 : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    const float dx = px - (a.x + t * vx), dy = py - (a.y + t * vy);
    return std::sqrt(dx * dx + dy * dy);
}

/* Coverage of an edge at signed distance d inside (positive) it. */
float edge(float d)
{
    return d <= -0.5f ? 0 : d >= 0.5f ? 1 : d + 0.5f;
}

/* A compass bearing (degrees clockwise from up) as a unit vector, y down. */
Pt bearing(float deg)
{
    return {std::sin(deg * kPi / 180), -std::cos(deg * kPi / 180)};
}

/* An icon in a 48x48 square, as for traffic on the right: strokes (round
 * capped), arrow heads, arcs, rectangles and discs, each white (the way to
 * go) or grey (a road not taken). */
struct Icon {
    struct Stroke {
        std::vector<Pt> pts;
        float half;
        bool grey;
    };
    struct Head {
        Pt tip, a, b;
    };
    struct Arc {
        Pt c;
        float r, half;
        float from, to;   /* bearings: the arc covers from..to clockwise */
        bool grey;
    };
    struct Box {
        float x0, y0, x1, y1;
        bool grey;
    };
    struct Disc {
        Pt c;
        float r;
    };
    std::vector<Stroke> strokes;
    std::vector<Head> heads;
    std::vector<Arc> arcs;
    std::vector<Box> boxes;
    std::vector<Disc> discs;
};

const float kHalf = 3.7f;      /* half the shaft's width */
const float kHeadLen = 12.5f;  /* base to tip */
const float kHeadHalf = 9.5f;  /* half the head's base */

/* pts as one path, each corner rounded into a curve of radius r (at most
 * half of either side). */
std::vector<Pt> rounded(const std::vector<Pt> &p, float r)
{
    std::vector<Pt> out;
    if (p.empty())
        return out;
    out.push_back(p[0]);
    for (size_t i = 1; i + 1 < p.size(); i++) {
        const Pt a = p[i - 1], b = p[i], c = p[i + 1];
        const float l1 = dist(a, b), l2 = dist(b, c);
        if (l1 <= 0 || l2 <= 0)
            continue;
        const float r1 = r < l1 / 2 ? r : l1 / 2, r2 = r < l2 / 2 ? r : l2 / 2;
        const Pt s = {b.x - (b.x - a.x) / l1 * r1, b.y - (b.y - a.y) / l1 * r1};
        const Pt e = {b.x + (c.x - b.x) / l2 * r2, b.y + (c.y - b.y) / l2 * r2};
        for (int k = 0; k <= 10; k++) {
            const float t = k / 10.0f, u = 1 - t;
            out.push_back({u * u * s.x + 2 * u * t * b.x + t * t * e.x, u * u * s.y + 2 * u * t * b.y + t * t * e.y});
        }
    }
    out.push_back(p.back());
    return out;
}

/* A white shaft along pts (corners rounded by r) and a head past its end. */
void arrow(Icon *ic, const std::vector<Pt> &pts, float r)
{
    const std::vector<Pt> path = rounded(pts, r);
    ic->strokes.push_back({path, kHalf, false});
    const Pt b = path.back(), a = path[path.size() - 2];
    const float l = dist(a, b);
    const Pt u = {(b.x - a.x) / l, (b.y - a.y) / l};
    ic->heads.push_back({{b.x + u.x * kHeadLen, b.y + u.y * kHeadLen},
                         {b.x - u.y * kHeadHalf, b.y + u.x * kHeadHalf},
                         {b.x + u.y * kHeadHalf, b.y - u.x * kHeadHalf}});
}

/* The roundabout: the ring grey, the way round it white from its foot
 * anticlockwise to the exit, the exit's arm and head along bearing exit. */
void roundabout(Icon *ic, int exit_deg)
{
    const Pt c = {24, 25};
    const float r = 10, ring = 2.6f;
    float e = (float)exit_deg;
    if (e > 180 || e <= -180)
        e = std::fmod(std::fmod(e + 180, 360.0f) + 360, 360.0f) - 180;
    /* the exit kept clear of the way in: the sharpest right at 140, back
     * (anticlockwise, all but round) down to the left of it */
    if (e > 140)
        e = e >= 165 ? -135 : 140;
    if (e < -135)
        e = -135;
    ic->arcs.push_back({c, r, ring, 0, 360, true});
    ic->strokes.push_back({{{24, 47}, {24, c.y + r}}, kHalf, false});
    /* anticlockwise from the foot (bearing 180) down to e */
    ic->arcs.push_back({c, r, ring, e, 180, false});
    const Pt u = bearing(e);
    const Pt s = {c.x + u.x * r, c.y + u.y * r}, b = {c.x + u.x * (r + 3), c.y + u.y * (r + 3)};
    ic->strokes.push_back({{s, b}, kHalf, false});
    ic->heads.push_back({{b.x + u.x * (kHeadLen - 2), b.y + u.y * (kHeadLen - 2)},
                         {b.x - u.y * (kHeadHalf - 1), b.y + u.x * (kHeadHalf - 1)},
                         {b.x + u.y * (kHeadHalf - 1), b.y - u.x * (kHeadHalf - 1)}});
}

/* The destination: a chequered flag on its pole, the pole at x. */
void flag(Icon *ic, float x)
{
    ic->strokes.push_back({{{x, 46}, {x, 6}}, 2.0f, false});
    const float x0 = x + 2, y0 = 6, cw = 5, ch = 5;
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 4; col++)
            ic->boxes.push_back({x0 + col * cw, y0 + row * ch, x0 + (col + 1) * cw, y0 + (row + 1) * ch,
                                 (row + col) % 2 == 1});
}

/* The icon of m as for traffic on the right, and whether it is drawn
 * mirrored (a left-hand kind: its right-hand one). */
Icon icon_of(const Maneuver &m, bool *mirror)
{
    Icon ic;
    *mirror = false;
    switch (m.kind) {
    case Maneuver::SlightLeft:
    case Maneuver::Left:
    case Maneuver::SharpLeft:
    case Maneuver::KeepLeft:
    case Maneuver::ExitLeft:
    case Maneuver::UTurnRight:
    case Maneuver::ArriveLeft:
        *mirror = true;
        break;
    default:
        break;
    }
    switch (m.kind) {
    case Maneuver::Straight: arrow(&ic, {{24, 47}, {24, 15}}, 0); break;
    case Maneuver::SlightLeft:
    case Maneuver::SlightRight: arrow(&ic, {{18, 47}, {18, 31}, {29, 20}}, 9); break;
    case Maneuver::Left:
    case Maneuver::Right: arrow(&ic, {{17, 47}, {17, 23}, {31, 23}}, 9); break;
    case Maneuver::SharpLeft:
    case Maneuver::SharpRight: arrow(&ic, {{14, 47}, {14, 13}, {30, 27}}, 10); break;
    /* back over the left; mirrored, over the right */
    case Maneuver::UTurn:
    case Maneuver::UTurnRight: arrow(&ic, {{32, 47}, {32, 12}, {15, 12}, {15, 27}}, 8); break;
    case Maneuver::KeepLeft:
    case Maneuver::KeepRight:
        ic.strokes.push_back({rounded({{20, 47}, {20, 33}, {14, 22}, {14, 4}}, 7), kHalf, true});
        arrow(&ic, {{20, 47}, {20, 33}, {30, 23}, {30, 15}}, 8);
        break;
    case Maneuver::ExitLeft:
    case Maneuver::ExitRight:
        ic.strokes.push_back({{{19, 47}, {19, 3}}, kHalf, true});
        arrow(&ic, {{19, 47}, {19, 30}, {29, 20}}, 9);
        break;
    case Maneuver::Roundabout: roundabout(&ic, m.exit_deg); break;
    case Maneuver::Arrive: flag(&ic, 15); break;
    /* the flag at the road's side: mirrored, on the left */
    case Maneuver::ArriveLeft:
    case Maneuver::ArriveRight:
        ic.strokes.push_back({{{12, 47}, {12, 4}}, kHalf, true});
        flag(&ic, 24);
        break;
    case Maneuver::Other:
        /* no direction to tell: a dot in the middle, no stroke */
        ic.discs.push_back({{24, 24}, 7});
        break;
    case Maneuver::None: break;
    }
    return ic;
}

/* inside distance of p to a triangle (positive inside) */
float tri_in(float fx, float fy, const Pt t[3])
{
    /* the winding decides which side is in */
    const float area = (t[1].x - t[0].x) * (t[2].y - t[0].y) - (t[1].y - t[0].y) * (t[2].x - t[0].x);
    float in = 1e9f;
    for (int i = 0; i < 3; i++) {
        const Pt p = t[i], q = t[(i + 1) % 3];
        const float ex = q.x - p.x, ey = q.y - p.y, el = std::sqrt(ex * ex + ey * ey);
        float s = ((fx - p.x) * ey - (fy - p.y) * ex) / el;
        if (area > 0)
            s = -s;
        in = s < in ? s : in;
    }
    return in;
}

/* the arc's signed inside distance at (fx, fy), in the icon's units: the
 * ring's band within from..to, round capped at both ends */
float arc_in(float fx, float fy, const Icon::Arc &a)
{
    const float dx = fx - a.c.x, dy = fy - a.c.y;
    float b = std::atan2(dx, -dy) * 180 / kPi;   /* bearing of the pixel */
    float span = a.to - a.from;
    if (span >= 360)
        return a.half - std::fabs(std::sqrt(dx * dx + dy * dy) - a.r);
    while (b < a.from)
        b += 360;
    while (b >= a.from + 360)
        b -= 360;
    if (b <= a.from + span)
        return a.half - std::fabs(std::sqrt(dx * dx + dy * dy) - a.r);
    const Pt p0 = {a.c.x + bearing(a.from).x * a.r, a.c.y + bearing(a.from).y * a.r};
    const Pt p1 = {a.c.x + bearing(a.to).x * a.r, a.c.y + bearing(a.to).y * a.r};
    const float d0 = dist({fx, fy}, p0), d1 = dist({fx, fy}, p1);
    return a.half - (d0 < d1 ? d0 : d1);
}

struct CardRgb {
    uint8_t r, g, b;
};

/* 0 White, 1 Ice Blue, 2 Green, 3 Amber, 4 Yellow, 5 M Red */
CardRgb palette_main(unsigned idx)
{
    static const CardRgb kMain[6] = {
        {255, 255, 255},
        {92,  225, 255},
        {56,  242, 140},
        {255, 179, 44},
        {255, 232, 74},
        {255, 90,  82},
    };
    return kMain[idx < 6 ? idx : 0];
}

CardRgb palette_sub(unsigned idx, bool accent_default)
{
    if (idx == 0)
        return accent_default ? CardRgb{150, 222, 255} : CardRgb{212, 224, 240};
    static const CardRgb kSub[6] = {
        {212, 224, 240},
        {184, 241, 255},
        {168, 247, 203},
        {255, 217, 138},
        {255, 243, 158},
        {255, 168, 163},
    };
    return kSub[idx < 6 ? idx : 0];
}

/* m's icon, drawn size x size pixels (48: the icon's own units) at ox, oy:
 * each pixel's centre taken back to the 48x48 drawing, and each edge's
 * distance to pixels again, so a smaller icon stays as smooth. */
void draw_icon(Canvas *c, const Maneuver &m, int ox, int oy, int size, CardRgb col = {255, 255, 255})
{
    bool mirror = false;
    const Icon ic = icon_of(m, &mirror);
    const float k = size / 48.0f;   /* pixels per unit of the drawing */
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            /* the pixel's centre, in the right-hand drawing */
            const float ux = (x + 0.5f) / k, fy = (y + 0.5f) / k;
            const float fx = mirror ? 48 - ux : ux;
            float white = 0, grey = 0;
            for (const Icon::Stroke &s : ic.strokes) {
                float d = 1e9f;
                for (size_t i = 0; i + 1 < s.pts.size(); i++) {
                    const float sd = seg_dist(fx, fy, s.pts[i], s.pts[i + 1]);
                    d = sd < d ? sd : d;
                }
                const float cov = edge((s.half - d) * k);
                float &dst = s.grey ? grey : white;
                dst = cov > dst ? cov : dst;
            }
            for (const Icon::Head &h : ic.heads) {
                const Pt t[3] = {h.tip, h.a, h.b};
                const float cov = edge(tri_in(fx, fy, t) * k);
                white = cov > white ? cov : white;
            }
            for (const Icon::Arc &a : ic.arcs) {
                const float cov = edge(arc_in(fx, fy, a) * k);
                float &dst = a.grey ? grey : white;
                dst = cov > dst ? cov : dst;
            }
            for (const Icon::Box &b : ic.boxes) {
                float in = fx - b.x0;
                in = b.x1 - fx < in ? b.x1 - fx : in;
                in = fy - b.y0 < in ? fy - b.y0 : in;
                in = b.y1 - fy < in ? b.y1 - fy : in;
                const float cov = edge(in * k);
                float &dst = b.grey ? grey : white;
                dst = cov > dst ? cov : dst;
            }
            for (const Icon::Disc &d : ic.discs) {
                const float cov = edge((d.r - dist({fx, fy}, d.c)) * k);
                white = cov > white ? cov : white;
            }
            /* grey under white: a road not taken shows only where the way
             * to go does not */
            if (grey > 0)
                c->blend(ox + x, oy + y, 118, 126, 140, grey);
            if (white > 0)
                c->blend(ox + x, oy + y, col.r, col.g, col.b, white);
        }
    }
}

/* runs with the pen at x, the baseline at y */
void draw_line(Canvas *c, const std::vector<CardRun> &runs, int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    for (const CardRun &run : runs) {
        const CardGlyph &gl = *run.g;
        const int gx = x + (run.x16 + 8) / 16 + gl.x, gy = y + run.dy + gl.y;
        for (int py = 0; py < gl.h; py++)
            for (int px = 0; px < gl.w; px++) {
                const uint8_t a = card_glyph_px(*run.f, gl, px, py);
                if (a)
                    c->blend(gx + px, gy + py, r, g, b, a / 255.0f);
            }
    }
}

}  // namespace

bool maneuver_kind(const std::string &name, Maneuver::Kind *out)
{
    static const struct {
        const char *name;
        Maneuver::Kind kind;
    } kinds[] = {{"none", Maneuver::None},
                 {"straight", Maneuver::Straight},
                 {"slight_left", Maneuver::SlightLeft},
                 {"left", Maneuver::Left},
                 {"sharp_left", Maneuver::SharpLeft},
                 {"slight_right", Maneuver::SlightRight},
                 {"right", Maneuver::Right},
                 {"sharp_right", Maneuver::SharpRight},
                 {"uturn", Maneuver::UTurn},
                 {"uturn_right", Maneuver::UTurnRight},
                 {"keep_left", Maneuver::KeepLeft},
                 {"keep_right", Maneuver::KeepRight},
                 {"exit_left", Maneuver::ExitLeft},
                 {"exit_right", Maneuver::ExitRight},
                 {"roundabout", Maneuver::Roundabout},
                 {"arrive", Maneuver::Arrive},
                 {"arrive_left", Maneuver::ArriveLeft},
                 {"arrive_right", Maneuver::ArriveRight},
                 {"other", Maneuver::Other}};
    for (const auto &k : kinds)
        if (name == k.name) {
            *out = k.kind;
            return true;
        }
    return false;
}

unsigned render_turn_card(const Maneuver &m, std::vector<uint8_t> *rgba, bool compact, unsigned size_pct,
                          unsigned alpha_pct, unsigned arrow_col, unsigned text_col)
{
    const CardRgb ac = palette_main(arrow_col);
    const CardRgb tc = palette_main(text_col);
    const CardRgb rc = palette_sub(text_col, false);
    const CardRgb ec = palette_sub(text_col, true);
    const unsigned w = size_pct <= 125 ? kTurnCardW : kTurnCardMaxW * 100 / size_pct;
    const unsigned h = compact ? kTurnCardCompactH : kTurnCardH;
    rgba->assign((size_t)w * h * 4, 0);
    if (m.kind == Maneuver::None)
        return w;
    Canvas c{rgba, h, w};
    /* the plate: dark rounded glass with user-adjustable opacity (0..100%) */
    const unsigned clamped_alpha = alpha_pct > 100 ? 100 : alpha_pct;
    if (clamped_alpha > 0) {
        const float plate_a = clamped_alpha / 100.0f;
        const float rad = compact ? 10 : 12;
        for (int y = 0; y < (int)h; y++)
            for (int x = 0; x < (int)w; x++) {
                const float fx = x + 0.5f, fy = y + 0.5f;
                const float cx = fx < rad ? rad : fx > w - rad ? w - rad : fx;
                const float cy = fy < rad ? rad : fy > h - rad ? h - rad : fy;
                const float d = std::sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
                c.blend(x, y, 16, 20, 28, edge(rad - d) * plate_a);
            }
    }
    const CardFont &df = card_font_distance(), &rf = card_font_road();
    /* Right-hand ETA + remaining travel time / distance segment. Shown whenever
     * arrival time OR remaining time/distance is available (not gated on arrival). */
    const int text_end = (int)w - 12, gap = 10;
    int arrival_w = 0, left_w = 0;
    const size_t space = m.arrival.find(' ');
    std::vector<CardRun> arrival = m.arrival.empty() ? std::vector<CardRun>()
                                                     : card_line(df, m.arrival.substr(0, space), 100, &arrival_w);
    if (!m.arrival.empty() && space != std::string::npos) {
        int suffix_w = 0;
        arrival_w += 4;
        for (CardRun run : card_line(rf, m.arrival.substr(space + 1), 40, &suffix_w)) {
            run.x16 += arrival_w * 16;
            arrival.push_back(run);
        }
        arrival_w += suffix_w;
    }
    std::string trip_line;
    if (!compact && !m.remaining_dist.empty() && !m.remaining.empty())
        trip_line = m.remaining_dist + " \xc2\xb7 " + m.remaining;
    else if (!m.remaining.empty())
        trip_line = m.remaining;
    else
        trip_line = m.remaining_dist;
    std::vector<CardRun> left = trip_line.empty() ? std::vector<CardRun>() : card_line(rf, trip_line, 128, &left_w);
    const bool has_seg = !arrival.empty() || !left.empty();
    auto divider = [&](int x, int y0, int y1) {
        for (int y = y0; y < y1; y++)
            c.blend(x, y, 96, 102, 112, 1);
    };
    if (compact) {
        /* one line: smaller arrow, distance + road on left, arrival + remaining time on right */
        draw_icon(&c, m, 6, 3, 28, ac);
        const int tx = 42, base = 25;
        int dw = 0, rw = 0;
        card_line(df, m.distance, 999, &dw);
        card_line(rf, m.road, 999, &rw);
        int seg_w = arrival_w + (!arrival.empty() && !left.empty() ? 8 : 0) + left_w;
        int seg_x = text_end - seg_w;
        /* Keep remaining time visible; only drop arrival if extremely cramped, never drop remaining alone. */
        if (!arrival.empty() && !left.empty() && tx + dw + gap + (rw < 32 ? rw : 32) > seg_x - 2 * gap) {
            arrival.clear();
            arrival_w = 0;
            seg_w = left_w;
            seg_x = text_end - seg_w;
        }
        const bool show_seg = !arrival.empty() || !left.empty();
        const int room_end = show_seg ? seg_x - 2 * gap : text_end;
        const std::vector<CardRun> dist = card_line(df, m.distance, room_end - tx, &dw);
        draw_line(&c, dist, tx, base, tc.r, tc.g, tc.b);
        const int rx = dist.empty() ? tx : tx + dw + gap;
        if (!show_seg || room_end - rx >= 16) {
            const std::vector<CardRun> road = card_line(rf, m.road, room_end - rx, nullptr);
            draw_line(&c, road, rx, base, rc.r, rc.g, rc.b);
        }
        if (show_seg) {
            divider(seg_x - gap, 7, 28);
            if (!arrival.empty())
                draw_line(&c, arrival, seg_x, base, tc.r, tc.g, tc.b);
            if (!left.empty())
                draw_line(&c, left, text_end - left_w, base, ec.r, ec.g, ec.b);
        }
        return w;
    }
    draw_icon(&c, m, 6, 4, 48, ac);
    /* top card: distance on top row, road on bottom row; ETA + remaining time/distance on right */
    const int tx = 62;
    const int seg_w = arrival_w > left_w ? arrival_w : left_w;
    const int div_x = text_end - seg_w - 12, room_end = has_seg ? div_x - gap : text_end;
    const std::vector<CardRun> road = card_line(rf, m.road, room_end - tx, nullptr);
    const int base = road.empty() ? 37 : 27;
    const std::vector<CardRun> dist = card_line(df, m.distance, room_end - tx, nullptr);
    draw_line(&c, dist, tx, base, tc.r, tc.g, tc.b);
    if (!road.empty())
        draw_line(&c, road, tx, 48, rc.r, rc.g, rc.b);
    if (has_seg) {
        divider(div_x, 10, (int)kTurnCardH - 10);
        if (!arrival.empty() && !left.empty()) {
            draw_line(&c, arrival, text_end - arrival_w, 27, tc.r, tc.g, tc.b);
            draw_line(&c, left, text_end - left_w, 48, ec.r, ec.g, ec.b);
        } else if (!arrival.empty()) {
            draw_line(&c, arrival, text_end - arrival_w, 37, tc.r, tc.g, tc.b);
        } else {
            draw_line(&c, left, text_end - left_w, 37, ec.r, ec.g, ec.b);
        }
    }
    return w;
}

int parse_distance_metres(const std::string &text)
{
    if (text.empty())
        return -1;
    std::string num;
    size_t i = 0;
    while (i < text.size() && std::isspace((unsigned char)text[i]))
        i++;
    bool saw_digit = false, saw_dot = false;
    for (; i < text.size(); i++) {
        const char ch = text[i];
        if (ch >= '0' && ch <= '9') {
            num.push_back(ch);
            saw_digit = true;
        } else if ((ch == '.' || ch == ',') && !saw_dot && saw_digit) {
            num.push_back('.');
            saw_dot = true;
        } else {
            break;
        }
    }
    if (!saw_digit)
        return -1;
    const double val = std::strtod(num.c_str(), nullptr);
    if (!std::isfinite(val) || val < 0)
        return -1;
    while (i < text.size() && std::isspace((unsigned char)text[i]))
        i++;
    std::string unit;
    for (; i < text.size(); i++) {
        const unsigned char ch = (unsigned char)text[i];
        if (std::isalpha(ch))
            unit.push_back((char)std::tolower(ch));
        else if (ch >= 0x80)
            unit.push_back(text[i]);
        else
            break;
    }
    double mult = 1.0;
    if (unit == "km" || unit == "\xe5\x85\xac\xe9\x87\x8c") /* 公里 */
        mult = 1000.0;
    else if (unit == "mi")
        mult = 1609.344;
    else if (unit == "ft")
        mult = 0.3048;
    else if (unit == "yd" || unit == "yds")
        mult = 0.9144;
    else if (unit == "m" || unit == "\xe7\xb1\xb3" || unit.empty()) /* 米 */
        mult = 1.0;
    const double m = val * mult;
    if (m > 2e8)
        return -1;
    return (int)std::lround(m);
}

int maneuver_distance_m(const Maneuver &m)
{
    if (m.distance_m >= 0)
        return m.distance_m;
    return parse_distance_metres(m.distance);
}

static void fill_hud_plate(Canvas *c, unsigned w, unsigned h)
{
    const float rad = 12.0f;
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++) {
            const float fx = x + 0.5f, fy = y + 0.5f;
            const float cx = fx < rad ? rad : fx > w - rad ? w - rad : fx;
            const float cy = fy < rad ? rad : fy > h - rad ? h - rad : fy;
            const float d = std::sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
            c->blend(x, y, 14, 18, 26, edge(rad - d) * 0.84f);
        }
}

void render_hud_arrow(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                      bool dark_plate, unsigned arrow_col)
{
    const unsigned w = kHudArrowW;
    const unsigned h = kHudArrowH;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    if (m.kind == Maneuver::None)
        return;
    Canvas c{rgba, h, w};
    if (dark_plate)
        fill_hud_plate(&c, w, h);
    /* Crisp large 64x64 navigation arrow centered in 76x76 bitmap */
    draw_icon(&c, m, 6, 6, 64, palette_main(arrow_col));
}

void render_hud_road(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                     bool dark_plate, unsigned text_col)
{
    const unsigned w = kHudRoadW;
    const unsigned h = kHudCardH;
    if (m.kind == Maneuver::None || (m.distance.empty() && m.road.empty())) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    Canvas c{rgba, h, w};
    if (dark_plate)
        fill_hud_plate(&c, w, h);
    const CardRgb tc = palette_main(text_col);
    const CardRgb rc = palette_sub(text_col, false);
    const CardRgb uc = text_col == 0 ? CardRgb{92, 225, 255} : palette_sub(text_col, true);
    const CardFont &df = card_font_distance(), &rf = card_font_road();
    const int pad = 10;
    const int room = (int)w - 2 * pad;
    const std::vector<CardRun> road = card_line(rf, m.road, room, nullptr);
    const int base = road.empty() ? 40 : 28;
    const size_t sp = m.distance.find(' ');
    if (sp != std::string::npos && sp > 0 && sp + 1 < m.distance.size()) {
        int num_w = 0;
        const std::vector<CardRun> num = card_line(df, m.distance.substr(0, sp), room, &num_w);
        draw_line(&c, num, pad, base, tc.r, tc.g, tc.b);
        const int uroom = room - num_w - 4;
        if (uroom > 12) {
            const std::vector<CardRun> unit = card_line(rf, m.distance.substr(sp + 1), uroom, nullptr);
            draw_line(&c, unit, pad + num_w + 5, base, uc.r, uc.g, uc.b);
        }
    } else {
        const std::vector<CardRun> dist = card_line(df, m.distance, room, nullptr);
        draw_line(&c, dist, pad, base, tc.r, tc.g, tc.b);
    }
    if (!road.empty())
        draw_line(&c, road, pad, 52, rc.r, rc.g, rc.b);
}

void render_hud_eta(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                    bool dark_plate, unsigned text_col)
{
    const unsigned w = kHudEtaW;
    const unsigned h = kHudCardH;
    std::string trip_line;
    if (!m.remaining_dist.empty() && !m.remaining.empty())
        trip_line = m.remaining_dist + " \xc2\xb7 " + m.remaining;
    else if (!m.remaining_dist.empty())
        trip_line = m.remaining_dist;
    else
        trip_line = m.remaining;
    if (m.kind == Maneuver::None || (m.arrival.empty() && trip_line.empty())) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    Canvas c{rgba, h, w};
    if (dark_plate)
        fill_hud_plate(&c, w, h);
    const CardRgb tc = palette_main(text_col);
    const CardRgb ec = palette_sub(text_col, true);
    const CardFont &df = card_font_distance(), &rf = card_font_road();
    int arrival_w = 0, trip_w = 0;
    const size_t space = m.arrival.find(' ');
    std::vector<CardRun> arrival = m.arrival.empty()
                                       ? std::vector<CardRun>()
                                       : card_line(df, m.arrival.substr(0, space), (int)w - 20, &arrival_w);
    if (!m.arrival.empty() && space != std::string::npos) {
        int suffix_w = 0;
        arrival_w += 4;
        for (CardRun run : card_line(rf, m.arrival.substr(space + 1), 44, &suffix_w)) {
            run.x16 += arrival_w * 16;
            arrival.push_back(run);
        }
        arrival_w += suffix_w;
    }
    std::vector<CardRun> trip = trip_line.empty() ? std::vector<CardRun>() : card_line(rf, trip_line, (int)w - 16, &trip_w);
    const int ax = ((int)w - arrival_w) / 2;
    const int rx = ((int)w - trip_w) / 2;
    if (!arrival.empty() && !trip.empty()) {
        draw_line(&c, arrival, ax, 28, tc.r, tc.g, tc.b);
        draw_line(&c, trip, rx, 52, ec.r, ec.g, ec.b);
    } else if (!arrival.empty()) {
        draw_line(&c, arrival, ax, 40, tc.r, tc.g, tc.b);
    } else {
        draw_line(&c, trip, rx, 40, ec.r, ec.g, ec.b);
    }
}

/* Ground-painted junction lane arrows (e.g. "L|S*|S*|R*") positioned right
 * beside the stock BMW HUD digital speed readout, avoiding the left 5AU zone. */
static void draw_lane_stroke(Canvas *c, float x0, float y0, float x1, float y1, float half,
                             const CardRgb &col, float alpha)
{
    const int bx0 = std::max(0, (int)std::floor(std::min(x0, x1) - half - 1));
    const int bx1 = std::min((int)c->w - 1, (int)std::ceil(std::max(x0, x1) + half + 1));
    const int by0 = std::max(0, (int)std::floor(std::min(y0, y1) - half - 1));
    const int by1 = std::min((int)c->h - 1, (int)std::ceil(std::max(y0, y1) + half + 1));
    const Pt a = {x0, y0}, b = {x1, y1};
    for (int y = by0; y <= by1; y++)
        for (int x = bx0; x <= bx1; x++) {
            const float d = half - seg_dist(x + 0.5f, y + 0.5f, a, b);
            const float cov = edge(d);
            if (cov > 0)
                c->blend(x, y, col.r, col.g, col.b, cov * alpha);
        }
}

static void draw_lane_head(Canvas *c, Pt tip, Pt p1, Pt p2, const CardRgb &col, float alpha)
{
    const float minx = std::min(tip.x, std::min(p1.x, p2.x)), maxx = std::max(tip.x, std::max(p1.x, p2.x));
    const float miny = std::min(tip.y, std::min(p1.y, p2.y)), maxy = std::max(tip.y, std::max(p1.y, p2.y));
    const int x0 = std::max(0, (int)std::floor(minx - 1)), x1 = std::min((int)c->w - 1, (int)std::ceil(maxx + 1));
    const int y0 = std::max(0, (int)std::floor(miny - 1)), y1 = std::min((int)c->h - 1, (int)std::ceil(maxy + 1));
    auto cross = [](Pt a, Pt b, float px, float py) { return (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x); };
    const float sign = cross(tip, p1, p2.x, p2.y) >= 0 ? 1.0f : -1.0f;
    const float l0 = std::max(1.0f, dist(tip, p1)), l1 = std::max(1.0f, dist(p1, p2)), l2 = std::max(1.0f, dist(p2, tip));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            const float px = x + 0.5f, py = y + 0.5f;
            const float d0 = sign * cross(tip, p1, px, py) / l0;
            const float d1 = sign * cross(p1, p2, px, py) / l1;
            const float d2 = sign * cross(p2, tip, px, py) / l2;
            const float cov = edge(std::min(d0, std::min(d1, d2)));
            if (cov > 0)
                c->blend(x, y, col.r, col.g, col.b, cov * alpha);
        }
}

static void draw_ground_arrow_slot(Canvas *c, float cx, float cy, const std::string &dirs,
                                   const CardRgb &col, float alpha)
{
    const float sw = 2.6f;
    const float by = cy + 17.0f;
    const bool hasS = dirs.find('S') != std::string::npos;
    const bool hasL = dirs.find('L') != std::string::npos;
    const bool hasR = dirs.find('R') != std::string::npos;
    const bool hasU = dirs.find('U') != std::string::npos;

    /* Compound Left + U-turn (exact AMap road sign: shared right-hand vertical
     * stem with top sharp left turn and lower left U-turn loop!) */
    if (hasL && hasU && !hasS && !hasR) {
        const float sx = cx + 6.0f;
        draw_lane_stroke(c, sx, by, sx, cy - 10.0f, sw, col, alpha);
        draw_lane_stroke(c, sx, cy - 10.0f, cx - 4.0f, cy - 10.0f, sw, col, alpha);
        draw_lane_head(c, {cx - 11.5f, cy - 10.0f}, {cx - 2.5f, cy - 16.0f}, {cx - 2.5f, cy - 4.0f}, col, alpha);
        draw_lane_stroke(c, sx, cy + 2.0f, cx - 3.5f, cy + 2.0f, sw * 0.92f, col, alpha);
        draw_lane_stroke(c, cx - 3.5f, cy + 2.0f, cx - 3.5f, cy + 10.5f, sw * 0.92f, col, alpha);
        draw_lane_head(c, {cx - 3.5f, cy + 16.5f}, {cx - 9.0f, cy + 8.5f}, {cx + 2.0f, cy + 8.5f}, col, alpha);
        return;
    }
    if (hasS) {
        const float sx = (hasL && !hasR) ? cx + 3.0f : (hasR && !hasL) ? cx - 3.0f : cx;
        draw_lane_stroke(c, sx, by, sx, cy - 7.0f, sw, col, alpha);
        draw_lane_head(c, {sx, cy - 17.5f}, {sx - 7.5f, cy - 5.5f}, {sx + 7.5f, cy - 5.5f}, col, alpha);
        if (hasL) {
            draw_lane_stroke(c, sx, cy + 2.0f, cx - 7.0f, cy + 2.0f, sw * 0.92f, col, alpha);
            draw_lane_head(c, {cx - 13.5f, cy + 2.0f}, {cx - 5.0f, cy - 4.0f}, {cx - 5.0f, cy + 8.0f}, col, alpha);
        }
        if (hasR) {
            draw_lane_stroke(c, sx, cy + 2.0f, cx + 7.0f, cy + 2.0f, sw * 0.92f, col, alpha);
            draw_lane_head(c, {cx + 13.5f, cy + 2.0f}, {cx + 5.0f, cy - 4.0f}, {cx + 5.0f, cy + 8.0f}, col, alpha);
        }
        return;
    }
    if (hasL) {
        const float sx = cx + 4.5f;
        draw_lane_stroke(c, sx, by, sx, cy - 8.5f, sw, col, alpha);
        draw_lane_stroke(c, sx, cy - 8.5f, cx - 5.0f, cy - 8.5f, sw, col, alpha);
        draw_lane_head(c, {cx - 13.5f, cy - 8.5f}, {cx - 3.5f, cy - 15.5f}, {cx - 3.5f, cy - 1.5f}, col, alpha);
    }
    if (hasR) {
        const float sx = cx - 4.5f;
        draw_lane_stroke(c, sx, by, sx, cy - 8.5f, sw, col, alpha);
        draw_lane_stroke(c, sx, cy - 8.5f, cx + 5.0f, cy - 8.5f, sw, col, alpha);
        draw_lane_head(c, {cx + 13.5f, cy - 8.5f}, {cx + 3.5f, cy - 15.5f}, {cx + 3.5f, cy - 1.5f}, col, alpha);
    }
    if (hasU) {
        draw_lane_stroke(c, cx + 5.5f, by, cx + 5.5f, cy - 8.5f, sw, col, alpha);
        draw_lane_stroke(c, cx + 5.5f, cy - 8.5f, cx - 4.5f, cy - 8.5f, sw, col, alpha);
        draw_lane_stroke(c, cx - 4.5f, cy - 8.5f, cx - 4.5f, cy + 5.5f, sw, col, alpha);
        draw_lane_head(c, {cx - 4.5f, cy + 13.5f}, {cx - 10.5f, cy + 4.0f}, {cx + 1.5f, cy + 4.0f}, col, alpha);
    }
}

static void draw_lane_poly(Canvas *c, const std::vector<Pt> &pts, float r, float half,
                           const CardRgb &col, float alpha)
{
    const std::vector<Pt> path = rounded(pts, r);
    if (path.size() < 2)
        return;
    float minx = path[0].x, maxx = path[0].x, miny = path[0].y, maxy = path[0].y;
    for (const Pt &p : path) {
        if (p.x < minx) minx = p.x;
        if (p.x > maxx) maxx = p.x;
        if (p.y < miny) miny = p.y;
        if (p.y > maxy) maxy = p.y;
    }
    const int x0 = std::max(0, (int)std::floor(minx - half - 1));
    const int x1 = std::min((int)c->w - 1, (int)std::ceil(maxx + half + 1));
    const int y0 = std::max(0, (int)std::floor(miny - half - 1));
    const int y1 = std::min((int)c->h - 1, (int)std::ceil(maxy + half + 1));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float best = 1e9f;
            for (size_t i = 0; i + 1 < path.size(); i++) {
                const float d = seg_dist(x + 0.5f, y + 0.5f, path[i], path[i + 1]);
                if (d < best) best = d;
            }
            const float cov = edge(half - best);
            if (cov > 0)
                c->blend(x, y, col.r, col.g, col.b, cov * alpha);
        }
}

/* Smooth BMW-style vector lane arrow drawn inside a 36x34 lane cell centred at
 * (cx, cy). Supports S, L, R, U and compound LU, SL, SR, SLR, SU, RU. */
static void draw_top_lane_slot(Canvas *c, float cx, float cy, const std::string &dirs,
                               const CardRgb &col, float alpha, bool bold)
{
    const float sw = bold ? 2.35f : 1.95f;
    const float by = cy + 15.0f;
    const bool hasS = dirs.find('S') != std::string::npos;
    const bool hasL = dirs.find('L') != std::string::npos;
    const bool hasR = dirs.find('R') != std::string::npos;
    const bool hasU = dirs.find('U') != std::string::npos;

    /* Compound Left + U-turn (exact top-left HUD style: right stem with rounded
     * U-turn arch + upper left branch). */
    if (hasL && hasU && !hasS && !hasR) {
        const float sx = cx + 4.8f;
        draw_lane_poly(c, {{sx, by}, {sx, cy - 11.0f}, {cx - 4.8f, cy - 11.0f}, {cx - 4.8f, cy + 3.0f}}, 4.6f, sw, col, alpha);
        draw_lane_head(c, {cx - 4.8f, cy + 9.5f}, {cx - 9.8f, cy + 1.5f}, {cx + 0.2f, cy + 1.5f}, col, alpha);
        draw_lane_poly(c, {{sx, cy - 4.5f}, {sx, cy - 10.5f}, {cx - 6.0f, cy - 10.5f}}, 3.2f, sw * 0.88f, col, alpha);
        draw_lane_head(c, {cx - 12.2f, cy - 10.5f}, {cx - 5.2f, cy - 15.2f}, {cx - 5.2f, cy - 5.8f}, col, alpha);
        return;
    }
    if (hasS) {
        const float sx = (hasL && !hasR) ? cx + 2.8f : (hasR && !hasL) ? cx - 2.8f : cx;
        draw_lane_stroke(c, sx, by, sx, cy - 6.5f, sw, col, alpha);
        draw_lane_head(c, {sx, cy - 15.0f}, {sx - 6.2f, cy - 5.0f}, {sx + 6.2f, cy - 5.0f}, col, alpha);
        if (hasL) {
            draw_lane_poly(c, {{sx, cy + 4.0f}, {sx, cy - 1.5f}, {cx - 6.2f, cy - 1.5f}}, 3.0f, sw * 0.90f, col, alpha);
            draw_lane_head(c, {cx - 11.8f, cy - 1.5f}, {cx - 4.6f, cy - 6.2f}, {cx - 4.6f, cy + 3.2f}, col, alpha);
        }
        if (hasR) {
            draw_lane_poly(c, {{sx, cy + 4.0f}, {sx, cy - 1.5f}, {cx + 6.2f, cy - 1.5f}}, 3.0f, sw * 0.90f, col, alpha);
            draw_lane_head(c, {cx + 11.8f, cy - 1.5f}, {cx + 4.6f, cy - 6.2f}, {cx + 4.6f, cy + 3.2f}, col, alpha);
        }
        if (hasU) {
            draw_lane_poly(c, {{sx, cy + 5.0f}, {sx, cy - 4.5f}, {cx - 6.0f, cy - 4.5f}, {cx - 6.0f, cy + 5.0f}}, 3.4f, sw * 0.85f, col, alpha);
            draw_lane_head(c, {cx - 6.0f, cy + 10.5f}, {cx - 10.2f, cy + 3.8f}, {cx - 1.8f, cy + 3.8f}, col, alpha);
        }
        return;
    }
    if (hasU && !hasL && !hasR) {
        const float sx = cx + 4.5f;
        draw_lane_poly(c, {{sx, by}, {sx, cy - 11.5f}, {cx - 4.5f, cy - 11.5f}, {cx - 4.5f, cy + 2.5f}}, 4.6f, sw, col, alpha);
        draw_lane_head(c, {cx - 4.5f, cy + 9.2f}, {cx - 9.8f, cy + 1.0f}, {cx + 0.8f, cy + 1.0f}, col, alpha);
        return;
    }
    if (hasL) {
        const float sx = cx + 4.0f;
        draw_lane_poly(c, {{sx, by}, {sx, cy - 6.5f}, {cx - 4.5f, cy - 6.5f}}, 4.2f, sw, col, alpha);
        draw_lane_head(c, {cx - 11.8f, cy - 6.5f}, {cx - 3.6f, cy - 12.2f}, {cx - 3.6f, cy - 0.8f}, col, alpha);
    }
    if (hasR) {
        const float sx = cx - 4.0f;
        draw_lane_poly(c, {{sx, by}, {sx, cy - 6.5f}, {cx + 4.5f, cy - 6.5f}}, 4.2f, sw, col, alpha);
        draw_lane_head(c, {cx + 11.8f, cy - 6.5f}, {cx + 3.6f, cy - 12.2f}, {cx + 3.6f, cy - 0.8f}, col, alpha);
    }
    if (hasU) {
        const float sx = cx + 4.5f;
        draw_lane_poly(c, {{sx, by}, {sx, cy - 11.0f}, {cx - 4.5f, cy - 11.0f}, {cx - 4.5f, cy + 2.5f}}, 4.4f, sw * 0.90f, col, alpha);
        draw_lane_head(c, {cx - 4.5f, cy + 9.0f}, {cx - 9.5f, cy + 1.2f}, {cx + 0.5f, cy + 1.2f}, col, alpha);
    }
}

/* Vector lane-guidance row positioned directly beneath the top-left HUD arrow
 * & road block: subtle dashed vertical dividers, muted cyan-blue non-recommended
 * arrows, bright white recommended arrows with cyan-blue underline bars. */
void render_hud_lanes(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                      bool dark_plate, unsigned arrow_col)
{
    const unsigned h = kHudLanesH;
    const std::string &spec = m.lanes;
    if (m.kind == Maneuver::None || spec.empty()) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    struct LaneSlot {
        std::string dirs;
        bool active = false;
    };
    std::vector<LaneSlot> slots;
    size_t pos = 0;
    while (pos <= spec.size() && slots.size() < 7) {
        const size_t sep = spec.find('|', pos);
        std::string tok = sep == std::string::npos ? spec.substr(pos) : spec.substr(pos, sep - pos);
        LaneSlot sl;
        for (char ch : tok) {
            if (ch == '*' || ch == '^')
                sl.active = true;
            else if (ch == 'S' || ch == 'L' || ch == 'R' || ch == 'U')
                sl.dirs.push_back(ch);
        }
        if (!sl.dirs.empty())
            slots.push_back(sl);
        if (sep == std::string::npos)
            break;
        pos = sep + 1;
    }
    if (slots.empty()) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    const int n = (int)slots.size();
    const float slot_w = std::min(38.0f, 240.0f / (float)n);
    const unsigned w = std::max(84u, ((unsigned)std::lround(slot_w * n + 18.0f) + 3u) & ~3u);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    Canvas c{rgba, h, w};
    if (dark_plate)
        fill_hud_plate(&c, w, h);

    const float total_w = slot_w * n;
    const float start_x = ((float)w - total_w) * 0.5f;
    const float cy = 22.0f;
    const CardRgb hi_col = palette_main(arrow_col);
    const CardRgb dim_col = {118, 192, 220};
    const CardRgb div_col = {178, 198, 214};
    const CardRgb bar_col = {78, 224, 248};

    /* Subtle dashed vertical dividers on both outer edges and between lanes */
    for (int i = 0; i <= n; i++) {
        const float dx = start_x + i * slot_w;
        for (float yy = 7.0f; yy < 38.0f; yy += 11.5f) {
            const float y1 = std::min(38.0f, yy + 6.5f);
            draw_lane_stroke(&c, dx, yy, dx, y1, 0.85f, div_col, (i == 0 || i == n) ? 0.36f : 0.48f);
        }
    }

    for (int i = 0; i < n; i++) {
        const float cx = start_x + (i + 0.5f) * slot_w;
        const bool act = slots[i].active;
        draw_top_lane_slot(&c, cx, cy, slots[i].dirs, act ? hi_col : dim_col, act ? 0.98f : 0.78f, act);
        if (act) {
            const float hw = slot_w * 0.34f;
            draw_lane_stroke(&c, cx - hw, 45.5f, cx + hw, 45.5f, 2.0f, bar_col, 0.96f);
        }
    }
}

void render_hud_speed_arrow(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                            bool dark_plate, unsigned arrow_col, unsigned text_col)
{
    (void)text_col;
    const unsigned h = kHudSpeedArrowH;
    const std::string &spec = m.lanes;
    if (spec.empty()) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    struct LaneSlot {
        std::string dirs;
        bool active = false;
    };
    std::vector<LaneSlot> slots;
    size_t pos = 0;
    while (pos <= spec.size() && slots.size() < 7) {
        const size_t sep = spec.find('|', pos);
        std::string tok = sep == std::string::npos ? spec.substr(pos) : spec.substr(pos, sep - pos);
        LaneSlot sl;
        for (char ch : tok) {
            if (ch == '*' || ch == '^')
                sl.active = true;
            else if (ch == 'S' || ch == 'L' || ch == 'R' || ch == 'U')
                sl.dirs.push_back(ch);
        }
        if (!sl.dirs.empty())
            slots.push_back(sl);
        if (sep == std::string::npos)
            break;
        pos = sep + 1;
    }
    if (slots.empty()) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        rgba->clear();
        return;
    }
    const int n = (int)slots.size();
    const float slot_w = std::min(44.0f, 256.0f / (float)n);
    const unsigned w = std::max(84u, ((unsigned)std::lround(slot_w * n + 18.0f) + 2u) & ~3u);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    Canvas c{rgba, h, w};
    if (dark_plate)
        fill_hud_plate(&c, w, h);

    const float total_w = slot_w * n;
    const float start_x = ((float)w - total_w) * 0.5f;
    const float cy = (float)h * 0.5f;
    const CardRgb hi_col = palette_main(arrow_col);
    const CardRgb dim_col = {168, 178, 192};
    const CardRgb line_col = {232, 238, 246};

    /* Authentic AMap road-sign solid white vertical outer borders (| ... |) */
    const float left_bar = start_x - 2.0f;
    const float right_bar = start_x + total_w + 2.0f;
    draw_lane_stroke(&c, left_bar, 6.0f, left_bar, (float)h - 6.0f, 1.3f, line_col, 0.92f);
    draw_lane_stroke(&c, right_bar, 6.0f, right_bar, (float)h - 6.0f, 1.3f, line_col, 0.92f);

    for (int i = 0; i < n; i++) {
        const float cx = start_x + (i + 0.5f) * slot_w;
        /* Crisp dashed vertical lane divider between lanes (:) */
        if (i > 0) {
            const float dx = start_x + i * slot_w;
            for (float yy = 7.0f; yy < (float)h - 8.0f; yy += 11.0f) {
                const float y1 = std::min((float)h - 7.0f, yy + 5.5f);
                draw_lane_stroke(&c, dx, yy, dx, y1, 0.95f, line_col, 0.72f);
            }
        }
        const CardRgb col = slots[i].active ? hi_col : dim_col;
        const float al = slots[i].active ? 0.98f : 0.38f;
        draw_ground_arrow_slot(&c, cx, cy, slots[i].dirs, col, al);
    }
}

void render_hud_guidance(const Maneuver &m, std::vector<uint8_t> *rgba, unsigned *out_w, unsigned *out_h,
                         bool dark_plate)
{
    const unsigned w = kHudCardW;
    const unsigned h = kHudCardH;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    rgba->assign((size_t)w * h * 4, 0);
    if (m.kind == Maneuver::None)
        return;
    Canvas c{rgba, h, w};
    if (dark_plate) {
        const float rad = 12.0f;
        for (int y = 0; y < (int)h; y++)
            for (int x = 0; x < (int)w; x++) {
                const float fx = x + 0.5f, fy = y + 0.5f;
                const float cx = fx < rad ? rad : fx > w - rad ? w - rad : fx;
                const float cy = fy < rad ? rad : fy > h - rad ? h - rad : fy;
                const float d = std::sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
                c.blend(x, y, 14, 18, 26, edge(rad - d) * 0.84f);
            }
    }
    const CardFont &df = card_font_distance(), &rf = card_font_road();
    const int text_end = (int)w - 12, gap = 10;

    /* Right-hand ETA + remaining trip distance/time block. */
    std::string trip_line;
    if (!m.remaining_dist.empty() && !m.remaining.empty())
        trip_line = m.remaining_dist + " \xc2\xb7 " + m.remaining; /* " · " */
    else if (!m.remaining_dist.empty())
        trip_line = m.remaining_dist;
    else
        trip_line = m.remaining;

    int arrival_w = 0, trip_w = 0;
    const size_t space = m.arrival.find(' ');
    std::vector<CardRun> arrival = m.arrival.empty() ? std::vector<CardRun>() : card_line(df, m.arrival.substr(0, space), 130, &arrival_w);
    if (!m.arrival.empty() && space != std::string::npos) {
        int suffix_w = 0;
        arrival_w += 4;
        for (CardRun run : card_line(rf, m.arrival.substr(space + 1), 44, &suffix_w)) {
            run.x16 += arrival_w * 16;
            arrival.push_back(run);
        }
        arrival_w += suffix_w;
    }
    std::vector<CardRun> trip = trip_line.empty() ? std::vector<CardRun>() : card_line(rf, trip_line, 155, &trip_w);
    const bool has_eta = !arrival.empty() || !trip.empty();
    const int seg_w = arrival_w > trip_w ? arrival_w : trip_w;
    const int div_x = text_end - seg_w - 12;
    const int room_end = has_eta ? (div_x - gap) : text_end;

    if (m.kind != Maneuver::None) {
        draw_icon(&c, m, 8, 6, 52);
        const int tx = 68;
        const std::vector<CardRun> road = card_line(rf, m.road, room_end - tx, nullptr);
        const int base = road.empty() ? 40 : 28;
        const std::vector<CardRun> dist = card_line(df, m.distance, room_end - tx, nullptr);
        draw_line(&c, dist, tx, base, 255, 255, 255);
        if (!road.empty())
            draw_line(&c, road, tx, 52, 212, 224, 240);
    }
    if (has_eta) {
        for (int y = 10; y < (int)kHudCardH - 10; y++)
            c.blend(div_x, y, 108, 120, 138, 0.9f);
        if (!arrival.empty() && !trip.empty()) {
            draw_line(&c, arrival, text_end - arrival_w, 28, 255, 255, 255);
            draw_line(&c, trip, text_end - trip_w, 52, 150, 222, 255);
        } else if (!arrival.empty()) {
            draw_line(&c, arrival, text_end - arrival_w, 40, 255, 255, 255);
        } else {
            draw_line(&c, trip, text_end - trip_w, 40, 150, 222, 255);
        }
    }
}

}  // namespace woc
