#include "ifrit_charge.h"
#include "config.h"
#include "game_addrs.h"
#include "log.h"
#include "overlay.h"
#include "mode.h"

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
// Per move: earliest / latest window frame seen. 0x3D measured in game (log of 2026-12-08): the
// window is on from frame 50 to the end of the charge (56), so frame 49 is the best release.
std::map<int, Window> g_learned = {{0x3D, Window{50, 56}}};
std::map<int, int> g_longest;      // per move: longest charge seen this session
bool g_barOn = false;             // F5
bool g_keyDown = false;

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

bool ifrit_charge::On() { return g_config.ifritChargeEnabled && g_barOn; }

void ifrit_charge::Update(bool focused) {
    if (!g_config.ifritChargeEnabled) return;
    // Toggle key (F5): the bar on / off. While it's on, the running mission can't set a PB,
    // the same as a room restart.
    const bool down = focused && g_config.ifritChargeKey && (GetAsyncKeyState(g_config.ifritChargeKey) & 0x8000) != 0;
    if (down && !g_keyDown) {
        g_barOn = !g_barOn;
        dlog::Write("[Ifrit] charge bar %s", g_barOn ? "on" : "off");
        mode::Say(g_barOn ? "Ifrit charge bar on: missions don't count for PBs while it's on."
                          : "Ifrit charge bar off.", 3500);
        if (!g_barOn) { g_charge.active = false; g_result.show = false; }
    }
    g_keyDown = down;
    if (!g_barOn) return;
    overlay::MarkPractice("Ifrit charge bar");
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
            // The release frame counts too: the game adds that frame before it works out the
            // damage, so the counter it uses is one more than the last one seen while holding.
            r.frames = (s.state[1] == g_charge.move && s.frames > (uint32_t)g_charge.frames) ? (int)s.frames
                                                                                           : g_charge.frames + 1;
            r.inWindow = (s.state[1] == g_charge.move) ? s.releasedMax != 0 : g_charge.windowNow;
            r.before = g_charge.power;
            r.seen = g_charge.seen;
            if (r.inWindow) {  // the game's own verdict: the window was on at the release frame
                if (r.seen.first < 0 || r.frames < r.seen.first) r.seen.first = r.frames;
                if (r.frames > r.seen.last) r.seen.last = r.frames;
            }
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

namespace {

// Damage on release at each charge frame, relative to the attack power before the bonus. A frame
// inside the max-charge window gets the window's fixed bonus (x4 on most moves); outside it the
// bonus grows with the frames, so late releases outside the window beat it.
float Mult(int move, int f, const Window& win, int16_t power) {
    const int16_t p = power > 0 ? power : 1000;
    const bool in = win.first >= 0 && f >= win.first && f <= win.last;
    return (float)Predict(move, f, in, p) / p;
}

ImU32 Lerp(ImU32 a, ImU32 b, float t) {
    t = std::min(1.0f, std::max(0.0f, t));
    auto ch = [&](int sh) { return (int)(((a >> sh) & 0xFF) * (1 - t) + ((b >> sh) & 0xFF) * t) << sh; };
    return (ImU32)(ch(0) | ch(8) | ch(16) | ch(24));
}

}  // namespace

void ifrit_charge::Draw() {
    if (!On()) return;
    const bool live = g_charge.active;
    if (!live && !g_result.show) return;

    const int move = live ? g_charge.move : g_result.move;
    // Live: the frame a release right now lands on (the counter so far + the release frame).
    const int frames = live ? g_charge.frames + 1 : g_result.frames;
    const int16_t power = live ? g_charge.power : g_result.before;
    Window win = g_learned.count(move) ? g_learned[move] : Window();
    const Window seen = live ? g_charge.seen : g_result.seen;
    if (seen.first >= 0) {
        if (win.first < 0 || seen.first < win.first) win.first = seen.first;
        if (seen.last > win.last) win.last = seen.last;
    }

    // Scale: up to the longest charge the move allows (56 frames; longer only if a
    // charge actually went further).
    int& longest = g_longest[move];
    longest = std::max(longest, frames);
    const int scale = std::max(g_config.ifritChargeFrames, longest);

    // Damage at each frame, and the full-charge (window) value it should beat.
    const float fullMult = Mult(move, 0, Window{0, 0}, power);  // the window's fixed bonus
    float best = fullMult;
    int bestFrame = -1;
    for (int f = 0; f <= scale; ++f) {
        const float m = Mult(move, f, win, power);
        if (m > best + 1e-4f) { best = m; bestFrame = f; }
    }

    const float k = overlay::UiScale();
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float w = g_config.ifritChargeWidth * k, h = 26.0f * k;
    const float cx = screen.x * 0.5f;
    const float cy = screen.y * g_config.ifritChargePosY;
    const ImVec2 lo(cx - w * 0.5f, cy - h * 0.5f), hi(cx + w * 0.5f, cy + h * 0.5f);
    const float cell = w / (scale + 1);
    auto X = [&](int f) { return lo.x + cell * f; };

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float text = 24.0f * k, small = 19.0f * k;
    const ImU32 white = IM_COL32(255, 255, 255, 255), dim = IM_COL32(190, 190, 190, 255);
    const ImU32 grey = IM_COL32(95, 95, 105, 255), yellow = IM_COL32(250, 215, 70, 255),
                hot = IM_COL32(255, 70, 40, 255), cyan = IM_COL32(90, 200, 255, 255);
    auto Shadowed = [&](float size, ImVec2 p, ImU32 c, const char* s) {
        dl->AddText(font, size, ImVec2(p.x + 2 * k, p.y + 2 * k), IM_COL32(0, 0, 0, 200), s);
        dl->AddText(font, size, p, c, s);
    };
    // Colour of a frame: grey up to the full-charge damage, then yellow -> red up to the best frame.
    auto FrameColor = [&](float m) {
        if (m <= fullMult + 1e-4f) return Lerp(IM_COL32(60, 60, 70, 255), grey, fullMult > 1 ? (m - 1) / (fullMult - 1) : 1);
        return Lerp(yellow, hot, best > fullMult ? (m - fullMult) / (best - fullMult) : 1);
    };

    dl->AddRectFilled(ImVec2(lo.x - 4 * k, lo.y - 4 * k), ImVec2(hi.x + 4 * k, hi.y + 4 * k), IM_COL32(0, 0, 0, 150), 6 * k);
    // Every frame of the move: dim ahead of the charge, bright for the frames charged so far.
    for (int f = 0; f <= scale; ++f) {
        const ImU32 c = FrameColor(Mult(move, f, win, power));
        const ImU32 a = f <= frames ? 0xFF000000 : 0x55000000;
        dl->AddRectFilled(ImVec2(X(f), lo.y), ImVec2(X(f + 1), hi.y), (c & 0x00FFFFFF) | a);
    }
    // Full-charge window: a cyan bracket under the bar.
    if (win.first >= 0) {
        const float y = hi.y + 3 * k;
        dl->AddLine(ImVec2(X(win.first), y), ImVec2(X(win.last + 1), y), cyan, 3 * k);
    }
    // Best frame: a white tick above the bar.
    if (bestFrame >= 0)
        dl->AddTriangleFilled(ImVec2(X(bestFrame) + cell * 0.5f, lo.y - 2 * k),
                              ImVec2(X(bestFrame) + cell * 0.5f - 6 * k, lo.y - 11 * k),
                              ImVec2(X(bestFrame) + cell * 0.5f + 6 * k, lo.y - 11 * k), white);
    // Ticks every 10 frames, the current frame, the outline.
    for (int f = 10; f <= scale; f += 10)
        dl->AddLine(ImVec2(X(f), hi.y - h * 0.3f), ImVec2(X(f), hi.y), IM_COL32(255, 255, 255, 110), 1.0f * k);
    const float cur = X(std::min(frames, scale) + 1);
    dl->AddLine(ImVec2(cur, lo.y - 3 * k), ImVec2(cur, hi.y + 3 * k), white, 2.5f * k);
    dl->AddRect(lo, hi, IM_COL32(255, 255, 255, 160), 3 * k, 0, 1.5f * k);

    char buf[160];
    const Window nowWin = win.first >= 0 ? win : Window{g_charge.windowNow ? frames : -1, g_charge.windowNow ? frames : -1};
    const float nowMult = live ? Mult(move, frames, nowWin, power)
                               : (g_result.afterKnown && g_result.before ? (float)g_result.after / g_result.before
                                                                          : Mult(move, frames, win, power));
    const ImU32 nowColor = nowMult > fullMult + 1e-4f ? FrameColor(nowMult) : white;

    // Above: move name, frame and the damage a release now gives.
    Shadowed(text, ImVec2(lo.x, lo.y - text - 14 * k), white, MoveName(move));
    snprintf(buf, sizeof(buf), "frame %d   x%.2f", frames, nowMult);
    float tw = font->CalcTextSizeA(text, FLT_MAX, 0, buf).x;
    Shadowed(text, ImVec2(hi.x - tw, lo.y - text - 14 * k), nowColor, buf);

    // Below: full charge vs best, or the release result.
    float y = hi.y + 10 * k;
    if (live) {
        if (bestFrame >= 0) snprintf(buf, sizeof(buf), "full charge x%.2f    best: frame %d  x%.2f", fullMult, bestFrame, best);
        else snprintf(buf, sizeof(buf), "full charge x%.2f", fullMult);
        tw = font->CalcTextSizeA(small, FLT_MAX, 0, buf).x;
        Shadowed(small, ImVec2(cx - tw * 0.5f, y), dim, buf);
    } else {
        const Result& r = g_result;
        const char* verdict = nowMult >= best - 1e-4f ? "BEST" : nowMult > fullMult + 1e-4f ? "above full charge"
                              : r.inWindow ? "full charge" : "below full charge";
        snprintf(buf, sizeof(buf), "Released on frame %d: x%.2f  (%s)", r.frames, nowMult, verdict);
        tw = font->CalcTextSizeA(text, FLT_MAX, 0, buf).x;
        Shadowed(text, ImVec2(cx - tw * 0.5f, y), nowMult > fullMult + 1e-4f ? nowColor : white, buf);
        y += text + 4 * k;
        if (r.afterKnown && r.before) snprintf(buf, sizeof(buf), "attack power %d -> %d", r.before, r.after);
        else snprintf(buf, sizeof(buf), "attack power %d", r.before);
        tw = font->CalcTextSizeA(small, FLT_MAX, 0, buf).x;
        Shadowed(small, ImVec2(cx - tw * 0.5f, y), dim, buf);
    }
}
