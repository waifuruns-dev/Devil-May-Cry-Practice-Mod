#include "ifrit_charge.h"
#include "config.h"
#include "game_addrs.h"
#include "log.h"
#include "overlay.h"

#include <windows.h>
#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <imgui.h>
#include <map>
#include <string>

namespace {

// Player fields (offsets into the player actor).
constexpr uintptr_t kState = 0x0;          // bytes: [0] state kind, [1] move, [2] step of the move
constexpr uintptr_t kChargeFrames = 0x1E50;
constexpr uintptr_t kAnimFlags = 0xE4B;    // bit 0x40: max-charge window (set by the animation)
constexpr uintptr_t kReleasedMax = 0x1E54; // 1 = released inside the window
constexpr uintptr_t kPower = 0x19A0;       // attack power (16-bit)
constexpr uintptr_t kMelee = 0x1BCC;       // 1 = Ifrit
constexpr uintptr_t kForm = 0x1C4C;        // 0 = normal devil arm (1 Sparda, 2 Yamato)
constexpr uint8_t kWindowBit = 0x40;

// The Ifrit moves that charge on a held attack button and use the window, and what the game does
// with the attack power on release (from each move's code).
enum class Rule { TimesFour, Meteor, Plus700 };
struct MoveInfo { const char* name; Rule rule; };
const std::map<int, MoveInfo> kMoves = {
    {0x3D, {"Ifrit charge (0x3D)", Rule::TimesFour}},  // power x4 in the window, else x(1 + frames/10)
    {0x36, {"Ifrit charge (0x36)", Rule::TimesFour}},  // same rule
    {0x25, {"Meteor", Rule::Meteor}},                  // +0x300 in the window, else +5 per frame
    {0x32, {"Ifrit charge (0x32)", Rule::Plus700}},    // +0x700 in the window, else +8 per frame
};

struct Sample {
    bool ok = false;
    uint8_t state[3] = {};
    uint32_t frames = 0;
    bool windowOn = false;
    uint32_t releasedMax = 0;
    int16_t power = 0;
    bool ifrit = false;
};

struct Window { int first = -1, last = -1; };  // charge frames the window bit was seen on

struct Charge {
    bool active = false;
    int move = 0;
    uint8_t step = 0;
    int frames = 0;
    bool windowNow = false;
    int16_t power = 0;          // attack power while charging (before the release bonus)
    Window seen;                // this charge
};

struct Result {
    bool show = false;
    int move = 0;
    int frames = 0;
    bool inWindow = false;
    int16_t before = 0, after = 0;
    bool afterKnown = false;
    Window seen;
    ULONGLONG at = 0;           // when released (ms)
    bool logged = false;
};

Sample g_prev;
int g_risingFrames = 0;         // consecutive frame-counter increases seen in a charge move
Charge g_charge;
Result g_result;
std::map<int, Window> g_learned;  // per move: earliest / latest window frame seen this session

bool Read(uintptr_t addr, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, n, &got) && got == n;
}

uintptr_t Player() {
    if (!g_addrs.actor) return 0;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uintptr_t p = 0;
    return Read(base + g_addrs.actor, &p, sizeof(p)) ? p : 0;
}

Sample ReadSample() {
    Sample s;
    const uintptr_t p = Player();
    if (!p) return s;
    uint8_t melee = 0, form = 0, flags = 0;
    if (!Read(p + kState, s.state, 3) || !Read(p + kChargeFrames, &s.frames, 4) || !Read(p + kAnimFlags, &flags, 1) ||
        !Read(p + kReleasedMax, &s.releasedMax, 4) || !Read(p + kPower, &s.power, 2) || !Read(p + kMelee, &melee, 1) ||
        !Read(p + kForm, &form, 1))
        return s;
    s.windowOn = (flags & kWindowBit) != 0;
    s.ifrit = melee == 1 && form == 0;
    s.ok = true;
    return s;
}

// Attack power the game would set if the button were released now (its own 16-bit arithmetic).
int16_t Predict(int move, int frames, bool inWindow, int16_t power) {
    const auto it = kMoves.find(move);
    if (it == kMoves.end()) return power;
    switch (it->second.rule) {
        case Rule::TimesFour:
            if (inWindow) return (int16_t)(uint16_t)((uint16_t)power << 2);
            return (int16_t)(uint16_t)((uint16_t)power + (uint16_t)((uint32_t)(frames * (int32_t)power) / 10u));
        case Rule::Meteor: return (int16_t)(uint16_t)((uint16_t)power + (inWindow ? 0x300 : frames * 5));
        case Rule::Plus700: return (int16_t)(uint16_t)((uint16_t)power + (inWindow ? 0x700 : frames * 8));
    }
    return power;
}

const char* MoveName(int move) {
    const auto it = kMoves.find(move);
    return it == kMoves.end() ? "Ifrit charge" : it->second.name;
}

void Learn(int move, const Window& w) {
    if (w.first < 0) return;
    Window& l = g_learned[move];
    if (l.first < 0 || w.first < l.first) l.first = w.first;
    if (w.last > l.last) l.last = w.last;
}

void LogResult() {
    Result& r = g_result;
    if (r.logged) return;
    r.logged = true;
    char win[48];
    if (r.seen.first >= 0) snprintf(win, sizeof(win), "window on at frames %d-%d", r.seen.first, r.seen.last);
    else snprintf(win, sizeof(win), "window never on");
    char pow[64];
    if (r.afterKnown && r.before != 0)
        snprintf(pow, sizeof(pow), "power %d -> %d (x%.2f)", r.before, r.after, (double)r.after / r.before);
    else snprintf(pow, sizeof(pow), "power %d -> (no change seen)", r.before);
    dlog::Write("[Ifrit] move 0x%02X released at charge frame %d, %s, game flag %s; %s", r.move, r.frames, win,
                r.inWindow ? "MAX" : "no", pow);
}

}  // namespace

void ifrit_charge::Update() {
    if (!g_config.ifritChargeEnabled) return;
    const Sample s = ReadSample();
    const ULONGLONG now = GetTickCount64();

    // After a release: the bonus lands on the attack power within a few frames. Take the first change.
    if (g_result.show && !g_result.afterKnown && s.ok && s.power != g_result.before) {
        g_result.after = s.power;
        g_result.afterKnown = true;
        LogResult();
    }
    if (g_result.show && !g_result.logged && now - g_result.at > 500) LogResult();
    if (g_result.show && now - g_result.at > (ULONGLONG)(g_config.ifritChargeHoldSeconds * 1000.0)) g_result.show = false;

    if (!s.ok) { g_prev = s; g_charge.active = false; g_risingFrames = 0; return; }
    const bool sameFrame = g_prev.ok && s.frames == g_prev.frames && s.state[1] == g_prev.state[1] &&
                           s.state[2] == g_prev.state[2];
    if (sameFrame && g_charge.active) {  // the overlay draws faster than the game runs: nothing new
        g_prev = s;
        return;
    }

    const bool chargeMove = s.ifrit && s.state[0] == 1 && kMoves.count(s.state[1]) != 0;

    if (g_charge.active) {
        if (!chargeMove || s.state[1] != g_charge.move || s.state[2] != g_charge.step) {
            // Released (or the move ended / was interrupted). The game decides "max" from the
            // window bit at this frame and stores it in +0x1E54.
            Result& r = g_result;
            r = Result();
            r.show = true;
            r.move = g_charge.move;
            r.frames = g_charge.frames;
            r.inWindow = (s.state[1] == g_charge.move) ? s.releasedMax != 0 : g_charge.windowNow;
            r.before = g_charge.power;
            r.seen = g_charge.seen;
            r.at = now;
            if (s.power != r.before) { r.after = s.power; r.afterKnown = true; }
            Learn(r.move, r.seen);
            g_charge.active = false;
            g_risingFrames = 0;
        } else if (s.frames != (uint32_t)g_charge.frames) {
            g_charge.frames = (int)s.frames;
            g_charge.windowNow = s.windowOn;
            g_charge.power = s.power;
            if (s.windowOn) {
                if (g_charge.seen.first < 0) g_charge.seen.first = g_charge.frames;
                g_charge.seen.last = g_charge.frames;
            }
        }
    } else if (chargeMove && g_prev.ok && s.state[1] == g_prev.state[1] && s.state[2] == g_prev.state[2] &&
               s.frames == g_prev.frames + 1) {
        // The charge counter goes up by one per frame only while the button is held.
        if (++g_risingFrames >= 2) {
            g_charge = Charge();
            g_charge.active = true;
            g_charge.move = s.state[1];
            g_charge.step = s.state[2];
            g_charge.frames = (int)s.frames;
            g_charge.windowNow = s.windowOn;
            g_charge.power = s.power;
            if (s.windowOn) g_charge.seen.first = g_charge.seen.last = g_charge.frames;
            g_result.show = false;
        }
    } else if (!sameFrame) {
        g_risingFrames = 0;
    }
    g_prev = s;
}

void ifrit_charge::Draw() {
    if (!g_config.ifritChargeEnabled) return;
    const bool live = g_charge.active;
    if (!live && !g_result.show) return;

    const int move = live ? g_charge.move : g_result.move;
    const int frames = live ? g_charge.frames : g_result.frames;
    const Window learned = g_learned.count(move) ? g_learned[move] : Window();
    const Window seen = live ? g_charge.seen : g_result.seen;

    const float k = overlay::UiScale();
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float w = g_config.ifritChargeWidth * k, h = 26.0f * k;
    const float cx = screen.x * 0.5f;
    const float cy = screen.y * g_config.ifritChargePosY;
    const ImVec2 lo(cx - w * 0.5f, cy - h * 0.5f), hi(cx + w * 0.5f, cy + h * 0.5f);

    // Scale: enough room past the window (or the charge so far) to see the whole move.
    int scale = 60;
    scale = std::max(scale, learned.last + 20);
    scale = std::max(scale, seen.last + 20);
    scale = std::max(scale, frames + 10);
    scale = (scale + 9) / 10 * 10;
    auto X = [&](float f) { return lo.x + w * std::min(1.0f, std::max(0.0f, f / scale)); };

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float text = 24.0f * k, small = 19.0f * k;
    const ImU32 white = IM_COL32(255, 255, 255, 255), dim = IM_COL32(190, 190, 190, 255);
    const ImU32 green = IM_COL32(90, 225, 110, 255), gold = IM_COL32(245, 190, 60, 255), red = IM_COL32(235, 80, 70, 255);
    auto Shadowed = [&](float size, ImVec2 p, ImU32 c, const char* s) {
        dl->AddText(font, size, ImVec2(p.x + 2 * k, p.y + 2 * k), IM_COL32(0, 0, 0, 200), s);
        dl->AddText(font, size, p, c, s);
    };

    // Background and the window zone (from every charge of this move so far, and this one).
    dl->AddRectFilled(ImVec2(lo.x - 4 * k, lo.y - 4 * k), ImVec2(hi.x + 4 * k, hi.y + 4 * k), IM_COL32(0, 0, 0, 150),
                      6 * k);
    dl->AddRectFilled(lo, hi, IM_COL32(40, 40, 40, 220), 4 * k);
    Window zone = learned;
    if (seen.first >= 0) {
        if (zone.first < 0 || seen.first < zone.first) zone.first = seen.first;
        if (seen.last > zone.last) zone.last = seen.last;
    }
    if (zone.first >= 0)
        dl->AddRectFilled(ImVec2(X((float)zone.first - 0.5f), lo.y), ImVec2(X((float)zone.last + 0.5f), hi.y),
                          IM_COL32(60, 170, 80, 120));

    // Fill: the charge so far. Green while the window is on, gold before it, red once it's past.
    bool inWindow = live ? g_charge.windowNow : g_result.inWindow;
    ImU32 fill = gold;
    if (inWindow) fill = green;
    else if (zone.last >= 0 && frames > zone.last) fill = red;
    dl->AddRectFilled(lo, ImVec2(X((float)frames), hi.y), (fill & 0x00FFFFFF) | 0xE6000000, 4 * k);

    // Ticks every 10 frames.
    for (int f = 10; f < scale; f += 10)
        dl->AddLine(ImVec2(X((float)f), hi.y - h * 0.3f), ImVec2(X((float)f), hi.y), IM_COL32(255, 255, 255, 90), 1.0f * k);
    dl->AddRect(lo, hi, IM_COL32(255, 255, 255, 160), 4 * k, 0, 1.5f * k);

    // Text above: move and frame count.
    char buf[160];
    Shadowed(text, ImVec2(lo.x, lo.y - text - 8 * k), white, MoveName(move));
    snprintf(buf, sizeof(buf), "frame %d", frames);
    const float bw = font->CalcTextSizeA(text, FLT_MAX, 0, buf).x;
    Shadowed(text, ImVec2(hi.x - bw, lo.y - text - 8 * k), inWindow ? green : white, buf);

    // Text below: what a release now would give, or what the release gave.
    float y = hi.y + 8 * k;
    if (live) {
        const int16_t p = g_charge.power, out = Predict(move, frames, inWindow, p);
        if (inWindow) snprintf(buf, sizeof(buf), "MAX - release now: power %d -> %d", p, out);
        else snprintf(buf, sizeof(buf), "release now: power %d -> %d (x%.2f)", p, out, p ? (double)out / p : 0.0);
        const float tw = font->CalcTextSizeA(small, FLT_MAX, 0, buf).x;
        Shadowed(small, ImVec2(cx - tw * 0.5f, y), inWindow ? green : dim, buf);
    } else {
        const Result& r = g_result;
        const char* verdict = r.inWindow ? "MAX" : (zone.first >= 0 && r.frames < zone.first) ? "EARLY"
                              : (zone.last >= 0 && r.frames > zone.last) ? "LATE" : "not max";
        snprintf(buf, sizeof(buf), "Released on frame %d: %s", r.frames, verdict);
        float tw = font->CalcTextSizeA(text, FLT_MAX, 0, buf).x;
        Shadowed(text, ImVec2(cx - tw * 0.5f, y), r.inWindow ? green : (zone.last >= 0 && r.frames > zone.last) ? red : gold, buf);
        y += text + 4 * k;
        if (r.afterKnown && r.before) snprintf(buf, sizeof(buf), "attack power %d -> %d (x%.2f)", r.before, r.after, (double)r.after / r.before);
        else snprintf(buf, sizeof(buf), "attack power %d", r.before);
        tw = font->CalcTextSizeA(small, FLT_MAX, 0, buf).x;
        Shadowed(small, ImVec2(cx - tw * 0.5f, y), dim, buf);
    }
}
