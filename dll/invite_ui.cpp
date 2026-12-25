// custom: [main::invite_ui], small native window for sending/answering invites without the overlay.
// The overlay hooks the input and the renderer of the game, which some games do not survive. This one
// is a plain topmost window in its own thread, with a second one below it that darkens the game. Windows
// puts them on top of the game, so it does not matter which graphics api the game uses. The keys are
// polled, so nothing is hooked at all.
#include "dll/invite_ui.h"

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <thread>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace invite_ui {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto REQUEST_LIFETIME = std::chrono::seconds(60);
constexpr auto INVITED_LIFETIME = std::chrono::seconds(8);
constexpr auto ONLINE_LIFETIME = std::chrono::seconds(6);
constexpr auto ONLINE_PAUSE = std::chrono::seconds(60); // don't repeat it when a connection flaps
constexpr auto COPIED_LIFETIME = std::chrono::seconds(2);
constexpr int MAX_NAME_LENGTH = 32;
constexpr int SETTINGS_HEIGHT = 336;
constexpr int MAX_VISIBLE_PEERS = 6;
constexpr BYTE DIM_ALPHA = 150;

constexpr COLORREF COL_BACK = RGB(27, 29, 38);
constexpr COLORREF COL_HEAD = RGB(35, 38, 50);
constexpr COLORREF COL_CARD = RGB(43, 47, 62);
constexpr COLORREF COL_CARD_REQUEST = RGB(45, 56, 88);
constexpr COLORREF COL_ACCENT = RGB(86, 128, 233);
constexpr COLORREF COL_ACCENT_HOT = RGB(112, 151, 246);
constexpr COLORREF COL_BUTTON = RGB(66, 72, 94);
constexpr COLORREF COL_BUTTON_HOT = RGB(84, 91, 118);
constexpr COLORREF COL_DONE = RGB(52, 92, 74);
constexpr COLORREF COL_TEXT = RGB(238, 240, 247);
constexpr COLORREF COL_MUTED = RGB(156, 163, 184);

const char *const LANGUAGES[] = {
    "english",
    "arabic",
    "bulgarian",
    "schinese",
    "tchinese",
    "czech",
    "danish",
    "dutch",
    "finnish",
    "french",
    "german",
    "greek",
    "hungarian",
    "italian",
    "japanese",
    "koreana",
    "norwegian",
    "polish",
    "portuguese",
    "brazilian",
    "romanian",
    "russian",
    "spanish",
    "latam",
    "swedish",
    "thai",
    "turkish",
    "ukrainian",
    "vietnamese",
    "croatian",
    "indonesian",
};
constexpr int LANGUAGE_COUNT = (int)(sizeof(LANGUAGES) / sizeof(LANGUAGES[0]));

enum class Card { invite, online, link };

struct Request {
    Card card = Card::invite;
    uint64_t friend_id = 0;
    std::string name{};
    uint64_t lobby_id = 0;
    std::string connect{};
    Clock::time_point expires{};
};

// shared between the game and the window thread, guarded by g_mutex
std::mutex g_mutex{};
std::vector<Peer> g_peers{};
std::vector<Request> g_requests{};
std::deque<Action> g_actions{};
Support g_support = Support::none;
std::string g_name{};
std::string g_language{};
uint64_t g_steam_id = 0;
std::vector<std::pair<uint64_t, Clock::time_point>> g_online_shown{};
bool g_open_wanted = false;
bool g_panel_open = false;

// set once before the thread starts
bool g_started = false;
std::vector<int> g_keys{};

enum class Hit { none, close, invite, join, accept, decline, invite_all, settings, language_prev, language_next, copy_id, save };

struct Button {
    RECT rc{};
    Hit hit = Hit::none;
    size_t index = 0;
};

// only used by the window thread
struct Window {
    HWND wnd = nullptr;
    HWND edit = nullptr;   // name in the settings
    HWND dim = nullptr;    // darkens the game while the panel is open
    HWND game = nullptr;
    bool had_focus = false;
    bool settings = false; // the panel shows the settings
    bool german = false;
    int language = 0;      // selected in the settings
    Clock::time_point copied_until{};
    HBRUSH edit_brush = nullptr;
    std::wstring clock{};
    bool panel = false;    // opened by the user, otherwise only incoming invites are shown
    bool visible = false;
    int dpi = 96;
    int scroll = 0;
    int width = 0, height = 0;
    HFONT font_title = nullptr, font_name = nullptr, font_small = nullptr, font_avatar = nullptr;
    int font_dpi = 0;
    std::vector<Button> buttons{};
    Hit hot = Hit::none;
    size_t hot_index = 0;
    // snapshot of the shared data, this is what is on the screen
    std::vector<Peer> peers{};
    std::vector<Request> requests{};
    Support support = Support::none;
    std::vector<std::pair<uint64_t, Clock::time_point>> invited{};
};

Window g_win{};

const wchar_t *tr(const wchar_t *german, const wchar_t *english)
{
    return g_win.german ? german : english;
}

int px(int value)
{
    return MulDiv(value, g_win.dpi, 96);
}

std::wstring to_wide(const std::string &str)
{
    if (str.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), nullptr, 0);
    std::wstring out((size_t)len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), &out[0], len);
    return out;
}

std::string to_utf8(const std::wstring &str)
{
    if (str.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, str.c_str(), (int)str.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, str.c_str(), (int)str.size(), &out[0], len, nullptr, nullptr);
    return out;
}

std::wstring key_text(int key)
{
    switch (key) {
    case VK_SHIFT: return tr(L"Umschalt", L"Shift");
    case VK_CONTROL: return tr(L"Strg", L"Ctrl");
    case VK_MENU: return L"Alt";
    case VK_TAB: return L"Tab";
    }
    return L"F" + std::to_wstring(key - VK_F1 + 1);
}

std::wstring keys_text()
{
    std::wstring out{};
    for (int key : g_keys) {
        if (!out.empty()) out += L"+";
        out += key_text(key);
    }
    return out;
}

// time since the game was started and the time of day
std::wstring clock_text()
{
    FILETIME created{}, unused{}, now{};
    GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused);
    GetSystemTimeAsFileTime(&now);
    auto ticks = [](const FILETIME &time) { return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime; };
    const uint64_t minutes = ticks(now) > ticks(created) ? (ticks(now) - ticks(created)) / 600000000ull : 0;
    SYSTEMTIME local{};
    GetLocalTime(&local);
    wchar_t text[96]{};
    swprintf(text, sizeof(text) / sizeof(text[0]), L"%ls %u:%02u h  \u00b7  %02u:%02u", tr(L"Gespielt", L"Played"),
        (unsigned)(minutes / 60), (unsigned)(minutes % 60), (unsigned)local.wHour, (unsigned)local.wMinute);
    return text;
}

void push_action(Kind kind, uint64_t friend_id = 0, uint64_t lobby_id = 0, const std::string &connect = {}, const std::string &language = {})
{
    Action action{};
    action.kind = kind;
    action.friend_id = friend_id;
    action.lobby_id = lobby_id;
    action.connect = connect;
    action.language = language;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_actions.push_back(action);
}

// ---------------------------------------------------------------------------------------------- drawing

struct Canvas {
    HDC dc = nullptr;
    uint32_t *bits = nullptr;
    int width = 0, height = 0;

    // anti-aliased rounded rectangle, radius = half of the size gives a circle
    void round_rect(const RECT &rc, float radius, COLORREF color)
    {
        GdiFlush();
        const float cx = (rc.left + rc.right) / 2.0f, cy = (rc.top + rc.bottom) / 2.0f;
        const float hx = (rc.right - rc.left) / 2.0f - radius, hy = (rc.bottom - rc.top) / 2.0f - radius;
        for (int y = std::max(0, (int)rc.top); y < std::min(height, (int)rc.bottom); ++y) {
            for (int x = std::max(0, (int)rc.left); x < std::min(width, (int)rc.right); ++x) {
                const float dx = std::max(std::fabs(x + 0.5f - cx) - hx, 0.0f);
                const float dy = std::max(std::fabs(y + 0.5f - cy) - hy, 0.0f);
                const float alpha = std::min(1.0f, std::max(0.0f, radius - std::sqrt(dx * dx + dy * dy) + 0.5f));
                if (alpha <= 0.0f) continue;
                uint32_t &dst = bits[y * width + x];
                auto mix = [alpha](uint32_t from, uint32_t to) {
                    return (uint32_t)(from + ((float)to - (float)from) * alpha + 0.5f);
                };
                dst = (mix((dst >> 16) & 255, GetRValue(color)) << 16)
                    | (mix((dst >> 8) & 255, GetGValue(color)) << 8)
                    | mix(dst & 255, GetBValue(color));
            }
        }
    }

    void text(const std::wstring &str, RECT rc, HFONT font, COLORREF color, UINT format)
    {
        SelectObject(dc, font);
        SetTextColor(dc, color);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, str.c_str(), (int)str.size(), &rc, format | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
};

COLORREF avatar_color(uint64_t id)
{
    static const COLORREF colors[] = {
        RGB(214, 96, 109), RGB(222, 140, 74), RGB(92, 168, 118),
        RGB(74, 160, 178), RGB(124, 112, 214), RGB(190, 98, 172),
    };
    return colors[(id ^ (id >> 7)) % (sizeof(colors) / sizeof(colors[0]))];
}

void ensure_fonts()
{
    if (g_win.font_dpi == g_win.dpi) return;
    for (HFONT font : { g_win.font_title, g_win.font_name, g_win.font_small, g_win.font_avatar }) {
        if (font) DeleteObject(font);
    }
    auto make = [](int size, int weight) {
        return CreateFontW(-px(size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    };
    g_win.font_title = make(17, FW_SEMIBOLD);
    g_win.font_name = make(15, FW_SEMIBOLD);
    g_win.font_small = make(12, FW_NORMAL);
    g_win.font_avatar = make(17, FW_BOLD);
    g_win.font_dpi = g_win.dpi;
}

void draw_button(Canvas &canvas, const RECT &rc, const std::wstring &text, Hit hit, size_t index, bool primary, bool enabled = true)
{
    const bool hot = enabled && g_win.hot == hit && g_win.hot_index == index;
    COLORREF color = primary ? (hot ? COL_ACCENT_HOT : COL_ACCENT) : (hot ? COL_BUTTON_HOT : COL_BUTTON);
    if (!enabled) color = COL_DONE;
    canvas.round_rect(rc, (float)px(7), color);
    canvas.text(text, rc, g_win.font_small, COL_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (enabled) g_win.buttons.push_back({ rc, hit, index });
}

void draw_person(Canvas &canvas, const RECT &card, uint64_t id, const std::wstring &name, const std::wstring &status, int text_right)
{
    const int size = px(38);
    RECT avatar{ card.left + px(12), 0, 0, 0 };
    avatar.top = card.top + px(11);
    avatar.right = avatar.left + size;
    avatar.bottom = avatar.top + size;
    canvas.round_rect(avatar, size / 2.0f, avatar_color(id));
    std::wstring initial = name.empty() ? L"?" : name.substr(0, 1);
    if (name.size() > 1 && IS_HIGH_SURROGATE(name[0])) initial = name.substr(0, 2);
    CharUpperBuffW(&initial[0], (DWORD)initial.size());
    canvas.text(initial, avatar, g_win.font_avatar, RGB(255, 255, 255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT rc{ avatar.right + px(12), card.top + px(10), text_right, card.top + px(31) };
    canvas.text(name, rc, g_win.font_name, COL_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    rc.top = rc.bottom;
    rc.bottom = card.top + px(50);
    canvas.text(status, rc, g_win.font_small, COL_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

bool recently_invited(uint64_t id)
{
    const auto now = Clock::now();
    for (const auto &entry : g_win.invited) {
        if (entry.first == id && entry.second > now) return true;
    }
    return false;
}

int visible_peers()
{
    return std::min(MAX_VISIBLE_PEERS, (int)g_win.peers.size());
}

int invitable_peers()
{
    if (g_win.support != Support::ready) return 0;
    return (int)std::count_if(g_win.peers.begin(), g_win.peers.end(), [](const Peer &peer) { return !peer.together; });
}

int card_height(const Request &request)
{
    return px(request.card == Card::online ? 68 : 112);
}

int content_height()
{
    if (g_win.panel && g_win.settings) return px(SETTINGS_HEIGHT);
    int height = px(48) + px(12);
    for (const auto &request : g_win.requests) height += card_height(request);
    if (g_win.panel && invitable_peers() > 1) height += px(42);
    if (g_win.panel) height += (g_win.peers.empty() ? px(68) : visible_peers() * px(68)) + px(8);
    return height + px(26);
}

RECT name_field()
{
    return { px(12), px(80), g_win.width - px(12), px(116) };
}

void draw_settings(Canvas &canvas)
{
    const int left = px(12), right = canvas.width - px(12);
    auto label = [&](int top, const wchar_t *text) {
        canvas.text(text, { left + px(2), px(top), right, px(top + 18) }, g_win.font_small, COL_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    };
    label(60, tr(L"Name", L"Name"));
    canvas.round_rect(name_field(), (float)px(7), COL_CARD); // the edit control is on top of it

    label(126, tr(L"Sprache der Spiele", L"Language of the games"));
    canvas.round_rect({ left, px(146), right, px(182) }, (float)px(7), COL_CARD);
    draw_button(canvas, { left + px(3), px(149), left + px(39), px(179) }, L"\u2039", Hit::language_prev, 0, false);
    draw_button(canvas, { right - px(39), px(149), right - px(3), px(179) }, L"\u203a", Hit::language_next, 0, false);
    canvas.text(to_wide(LANGUAGES[g_win.language]), { left + px(42), px(146), right - px(42), px(182) },
        g_win.font_name, COL_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    uint64_t steam_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        steam_id = g_steam_id;
    }
    label(192, tr(L"Steam-ID", L"Steam ID"));
    canvas.round_rect({ left, px(212), right, px(248) }, (float)px(7), COL_CARD);
    canvas.text(std::to_wstring(steam_id), { left + px(12), px(212), right - px(110), px(248) },
        g_win.font_name, COL_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    const bool copied = g_win.copied_until > Clock::now();
    draw_button(canvas, { right - px(99), px(215), right - px(3), px(245) },
        copied ? tr(L"Kopiert", L"Copied") : tr(L"Kopieren", L"Copy"), Hit::copy_id, 0, false, !copied);

    draw_button(canvas, { left, px(262), right, px(298) }, tr(L"Speichern", L"Save"), Hit::save, 0, true);
    canvas.text(tr(L"Gilt f\u00fcr alle Spiele, die Sprache erst nach einem Neustart", L"Used by all games, the language after a restart"),
        { left, canvas.height - px(30), right, canvas.height - px(8) }, g_win.font_small, COL_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

void draw(Canvas &canvas)
{
    g_win.buttons.clear();
    const int width = canvas.width, pad = px(12);
    const bool can_invite = g_win.support == Support::ready;

    canvas.round_rect({ 0, 0, width, canvas.height }, 0.0f, COL_BACK);
    canvas.round_rect({ 0, 0, width, px(48) }, 0.0f, COL_HEAD);
    canvas.round_rect({ 0, px(46), width, px(48) }, 0.0f, COL_ACCENT);
    const wchar_t *title = tr(L"Mitspieler", L"Players");
    if (g_win.panel && g_win.settings) title = tr(L"Einstellungen", L"Settings");
    else if (!g_win.panel && !g_win.requests.empty()) {
        if (g_win.requests[0].card == Card::invite) title = tr(L"Einladung", L"Invitation");
        if (g_win.requests[0].card == Card::link) title = tr(L"Webseite", L"Web page");
    }
    canvas.text(title, { px(16), 0, width - px(g_win.panel ? 250 : 16), px(46) }, g_win.font_title, COL_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (g_win.panel) {
        RECT rc{ width - px(42), px(9), width - px(12), px(38) };
        if (g_win.hot == Hit::close) canvas.round_rect(rc, (float)px(7), COL_BUTTON_HOT);
        canvas.text(L"\u2715", rc, g_win.font_name, COL_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        g_win.buttons.push_back({ rc, Hit::close, 0 });

        rc = { width - px(78), px(9), width - px(48), px(38) };
        if (g_win.hot == Hit::settings) canvas.round_rect(rc, (float)px(7), COL_BUTTON_HOT);
        canvas.text(g_win.settings ? L"\u2190" : L"\u2699", rc, g_win.font_title, COL_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        g_win.buttons.push_back({ rc, Hit::settings, 0 });

        canvas.text(g_win.clock, { width - px(250), 0, width - px(88), px(46) }, g_win.font_small, COL_MUTED,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        if (g_win.settings) {
            draw_settings(canvas);
            return;
        }
    }

    int top = px(48) + px(12);
    for (size_t i = 0; i < g_win.requests.size(); top += card_height(g_win.requests[i]), ++i) {
        const auto &request = g_win.requests[i];
        if (request.card == Card::online) {
            RECT card{ pad, top, width - pad, top + px(60) };
            canvas.round_rect(card, (float)px(10), COL_CARD);
            draw_person(canvas, card, request.friend_id, to_wide(request.name),
                tr(L"spielt jetzt auch", L"is playing now too"), card.right - px(12));
            continue;
        }
        const bool link = request.card == Card::link;
        RECT card{ pad, top, width - pad, top + px(104) };
        canvas.round_rect(card, (float)px(10), COL_CARD_REQUEST);
        if (link) {
            canvas.text(tr(L"Das Spiel m\u00f6chte eine Webseite \u00f6ffnen", L"The game wants to open a web page"),
                { card.left + px(14), card.top + px(10), card.right - px(12), card.top + px(31) },
                g_win.font_name, COL_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            canvas.text(to_wide(request.connect), { card.left + px(14), card.top + px(31), card.right - px(12), card.top + px(50) },
                g_win.font_small, COL_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        } else {
            draw_person(canvas, card, request.friend_id, to_wide(request.name),
                tr(L"l\u00e4dt dich zum Mitspielen ein", L"invites you to play"), card.right - px(12));
        }
        const int mid = (card.left + card.right) / 2, button_top = card.top + px(60);
        draw_button(canvas, { card.left + px(12), button_top, mid - px(4), button_top + px(32) },
            link ? tr(L"Im Browser \u00f6ffnen", L"Open in browser") : tr(L"Beitreten", L"Join"), Hit::accept, i, true);
        draw_button(canvas, { mid + px(4), button_top, card.right - px(12), button_top + px(32) },
            tr(L"Ablehnen", L"Decline"), Hit::decline, i, false);
    }

    if (g_win.panel) {
        if (g_win.peers.empty()) {
            canvas.text(tr(L"Noch niemand da.\nDas Spiel muss beim anderen schon laufen.",
                L"Nobody here yet.\nThe other player has to start the game first."),
                { pad, top + px(14), width - pad, top + px(60) }, g_win.font_small, COL_MUTED, DT_CENTER);
        }
        for (int row = 0; row < visible_peers(); ++row, top += px(68)) {
            const size_t i = (size_t)(row + g_win.scroll);
            const auto &peer = g_win.peers[i];
            RECT card{ pad, top, width - pad, top + px(60) };
            canvas.round_rect(card, (float)px(10), COL_CARD);
            int right = card.right - px(12);
            const int button_top = card.top + px(14), button_width = px(88);
            if (can_invite && !peer.together) {
                const bool done = recently_invited(peer.id);
                draw_button(canvas, { right - button_width, button_top, right, button_top + px(32) },
                    done ? tr(L"Eingeladen", L"Invited") : tr(L"Einladen", L"Invite"), Hit::invite, i, true, !done);
                right -= button_width + px(8);
            }
            if (peer.can_join && !peer.together) {
                draw_button(canvas, { right - button_width, button_top, right, button_top + px(32) },
                    tr(L"Beitreten", L"Join"), Hit::join, i, !can_invite);
                right -= button_width + px(8);
            }
            draw_person(canvas, card, peer.id, to_wide(peer.name),
                peer.together ? tr(L"in deiner Runde", L"in your session") : peer.can_join ? tr(L"in einer Runde", L"in a session") : tr(L"im Spiel", L"in game"), right);
        }
    }

    if (g_win.panel && invitable_peers() > 1) {
        const bool done = std::all_of(g_win.peers.begin(), g_win.peers.end(),
            [](const Peer &peer) { return peer.together || recently_invited(peer.id); });
        draw_button(canvas, { pad, top, width - pad, top + px(34) },
            done ? tr(L"Alle eingeladen", L"Everyone invited") : tr(L"Alle einladen", L"Invite everyone"), Hit::invite_all, 0, true, !done);
    }

    std::wstring hint = keys_text() + (g_win.panel ? tr(L" schlie\u00dft das Fenster", L" closes this window")
                                                   : tr(L" \u00f6ffnet die Mitspielerliste", L" opens the player list"));
    if (g_win.panel && !g_win.peers.empty()) {
        switch (g_win.support) {
        case Support::none:
            hint = tr(L"Einladen geht, sobald das Spiel eine Runde daf\u00fcr anbietet", L"Inviting works once the game offers a session for it");
            break;
        case Support::full:
            hint = tr(L"Deine Runde ist voll", L"Your session is full");
            break;
        case Support::locked:
            hint = tr(L"Das Spiel l\u00e4sst gerade niemanden in deine Runde", L"The game doesn't let anyone join your session right now");
            break;
        case Support::ready:
            break;
        }
    }
    canvas.text(hint, { pad, canvas.height - px(28), width - pad, canvas.height - px(6) },
        g_win.font_small, COL_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

void paint(HDC target)
{
    RECT rc{};
    GetClientRect(g_win.wnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = rc.right;
    info.bmiHeader.biHeight = -rc.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    Canvas canvas{};
    canvas.width = rc.right;
    canvas.height = rc.bottom;
    canvas.dc = CreateCompatibleDC(target);
    void *bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(target, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (canvas.dc && bitmap) {
        canvas.bits = static_cast<uint32_t *>(bits);
        HGDIOBJ old_bitmap = SelectObject(canvas.dc, bitmap);
        HGDIOBJ old_font = GetCurrentObject(canvas.dc, OBJ_FONT);
        ensure_fonts();
        draw(canvas);
        BitBlt(target, 0, 0, rc.right, rc.bottom, canvas.dc, 0, 0, SRCCOPY);
        SelectObject(canvas.dc, old_font);
        SelectObject(canvas.dc, old_bitmap);
    }
    if (bitmap) DeleteObject(bitmap);
    if (canvas.dc) DeleteDC(canvas.dc);
}

// ----------------------------------------------------------------------------------------------- window

struct FindGame {
    HWND wnd = nullptr;
    long long area = 0;
};

BOOL CALLBACK find_game_window(HWND wnd, LPARAM param)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(wnd, &pid);
    if (pid != GetCurrentProcessId() || wnd == g_win.wnd || wnd == g_win.dim || !IsWindowVisible(wnd)) return TRUE;
    RECT rc{};
    GetWindowRect(wnd, &rc);
    auto *best = reinterpret_cast<FindGame *>(param);
    const long long area = (long long)(rc.right - rc.left) * (rc.bottom - rc.top);
    if (area > best->area) *best = { wnd, area };
    return TRUE;
}

void layout(bool reposition)
{
    if (reposition) {
        FindGame game{};
        EnumWindows(find_game_window, reinterpret_cast<LPARAM>(&game));
        g_win.game = game.wnd;
        static const auto get_dpi = reinterpret_cast<UINT(WINAPI *)(HWND)>(
            reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
        const UINT dpi = (get_dpi && game.wnd) ? get_dpi(game.wnd) : 0;
        if (dpi) g_win.dpi = (int)dpi;
    }
    g_win.scroll = std::max(0, std::min(g_win.scroll, (int)g_win.peers.size() - MAX_VISIBLE_PEERS));

    const int width = px(420), height = content_height();
    if (!reposition && width == g_win.width && height == g_win.height) return;
    g_win.width = width;
    g_win.height = height;

    UINT flags = SWP_NOACTIVATE;
    int x = 0, y = 0;
    if (reposition) {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(MonitorFromWindow(g_win.game, MONITOR_DEFAULTTOPRIMARY), &monitor);
        RECT area = monitor.rcWork, game{};
        if (g_win.game && GetWindowRect(g_win.game, &game)) IntersectRect(&area, &game, &monitor.rcMonitor);
        if (IsRectEmpty(&area)) area = monitor.rcWork;
        if (g_win.panel && g_win.dim) {
            SetWindowPos(g_win.dim, HWND_TOPMOST, area.left, area.top, area.right - area.left, area.bottom - area.top,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        x = g_win.panel ? (area.left + area.right - width) / 2 : area.right - width - px(24);
        y = g_win.panel ? area.top + (area.bottom - area.top - height) / 3 : area.top + px(48);
        x = std::max(x, (int)area.left);
        y = std::max(y, (int)area.top);
    } else {
        flags |= SWP_NOMOVE;
    }
    SetWindowPos(g_win.wnd, HWND_TOPMOST, x, y, width, height, flags);
}

// place the edit control or hide it
void place_edit()
{
    if (!g_win.edit) return;
    if (!(g_win.panel && g_win.settings)) {
        if (GetFocus() == g_win.edit) SetFocus(g_win.wnd);
        ShowWindow(g_win.edit, SW_HIDE);
        return;
    }
    ensure_fonts();
    SendMessageW(g_win.edit, WM_SETFONT, reinterpret_cast<WPARAM>(g_win.font_name), TRUE);
    const RECT rc = name_field();
    SetWindowPos(g_win.edit, nullptr, rc.left + px(12), rc.top + px(8), rc.right - rc.left - px(24), rc.bottom - rc.top - px(14),
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void set_settings(bool open)
{
    if (open) {
        std::string name{}, language{};
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            name = g_name;
            language = g_language;
        }
        g_win.language = 0;
        for (int i = 0; i < LANGUAGE_COUNT; ++i) {
            if (language == LANGUAGES[i]) g_win.language = i;
        }
        SetWindowTextW(g_win.edit, to_wide(name).c_str());
    }
    g_win.settings = open;
    layout(false);
    place_edit();
}

void copy_id()
{
    std::wstring text{};
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        text = std::to_wstring(g_steam_id);
    }
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return;
    if (void *target = GlobalLock(memory)) {
        std::copy_n(text.c_str(), text.size() + 1, static_cast<wchar_t *>(target));
        GlobalUnlock(memory);
        if (OpenClipboard(g_win.wnd)) {
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, memory)) {
                memory = nullptr; // belongs to the clipboard now
                g_win.copied_until = Clock::now() + COPIED_LIFETIME;
            }
            CloseClipboard();
        }
    }
    if (memory) GlobalFree(memory);
}

void save_profile()
{
    wchar_t text[MAX_NAME_LENGTH + 1]{};
    GetWindowTextW(g_win.edit, text, MAX_NAME_LENGTH + 1);
    std::wstring name = text;
    const size_t first = name.find_first_not_of(L" \t");
    if (first == std::wstring::npos) { // an empty name is not allowed
        SetFocus(g_win.edit);
        return;
    }
    name = name.substr(first, name.find_last_not_of(L" \t") - first + 1);
    push_action(Kind::save, 0, 0, to_utf8(name), LANGUAGES[g_win.language]);
    set_settings(false);
}

void show(bool panel)
{
    g_win.panel = panel;
    g_win.settings = false;
    g_win.clock = clock_text();
    place_edit();
    if (panel) g_win.scroll = 0;
    g_win.had_focus = false;
    layout(true);
    g_win.visible = true;
    if (panel) {
        // taking the focus makes the game release the mouse
        ShowWindow(g_win.wnd, SW_SHOW);
        SetForegroundWindow(g_win.wnd);
        SetFocus(g_win.wnd);
        ClipCursor(nullptr);
    } else {
        ShowWindow(g_win.wnd, SW_SHOWNOACTIVATE);
    }
    InvalidateRect(g_win.wnd, nullptr, FALSE);
}

void hide()
{
    const bool give_back = g_win.panel && GetForegroundWindow() == g_win.wnd;
    g_win.panel = false;
    g_win.settings = false;
    place_edit();
    g_win.visible = false;
    g_win.hot = Hit::none;
    if (give_back && g_win.game && IsWindow(g_win.game)) SetForegroundWindow(g_win.game);
    ShowWindow(g_win.wnd, SW_HIDE);
    if (g_win.dim) ShowWindow(g_win.dim, SW_HIDE);
}

void set_panel(bool open)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_panel_open == open) return;
        g_panel_open = open;
        // the player list has them too
        if (open) g_requests.erase(std::remove_if(g_requests.begin(), g_requests.end(),
            [](const Request &item) { return item.card == Card::online; }), g_requests.end());
    }
    push_action(open ? Kind::opened : Kind::closed);
    if (open) {
        show(true);
    } else {
        hide(); // refresh() shows pending invites again
    }
}

void remove_request(const Request &request)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.erase(std::remove_if(g_requests.begin(), g_requests.end(), [&request](const Request &item) {
        return item.card == request.card && item.friend_id == request.friend_id && item.lobby_id == request.lobby_id && item.connect == request.connect;
    }), g_requests.end());
}

void click(Hit hit, size_t index)
{
    switch (hit) {
    case Hit::close:
        set_panel(false);
        break;
    case Hit::invite:
        if (index < g_win.peers.size()) {
            const uint64_t id = g_win.peers[index].id;
            push_action(Kind::invite, id);
            g_win.invited.emplace_back(id, Clock::now() + INVITED_LIFETIME);
        }
        break;
    case Hit::invite_all:
        for (const auto &peer : g_win.peers) {
            if (peer.together || recently_invited(peer.id)) continue;
            push_action(Kind::invite, peer.id);
            g_win.invited.emplace_back(peer.id, Clock::now() + INVITED_LIFETIME);
        }
        break;
    case Hit::settings:
        set_settings(!g_win.settings);
        break;
    case Hit::language_prev:
        g_win.language = (g_win.language + LANGUAGE_COUNT - 1) % LANGUAGE_COUNT;
        break;
    case Hit::language_next:
        g_win.language = (g_win.language + 1) % LANGUAGE_COUNT;
        break;
    case Hit::copy_id:
        copy_id();
        break;
    case Hit::save:
        save_profile();
        break;
    case Hit::join:
        if (index < g_win.peers.size()) {
            push_action(Kind::join, g_win.peers[index].id);
            set_panel(false);
        }
        break;
    case Hit::accept:
    case Hit::decline:
        if (index < g_win.requests.size()) {
            const Request request = g_win.requests[index];
            remove_request(request);
            if (hit == Hit::accept) {
                push_action(request.card == Card::link ? Kind::link : Kind::accept, request.friend_id, request.lobby_id, request.connect);
                set_panel(false);
            }
        }
        break;
    case Hit::none:
        break;
    }
    InvalidateRect(g_win.wnd, nullptr, FALSE);
}

const Button *button_at(POINT pt)
{
    for (const auto &button : g_win.buttons) {
        if (PtInRect(&button.rc, pt)) return &button;
    }
    return nullptr;
}

void set_hot(const Button *button)
{
    const Hit hit = button ? button->hit : Hit::none;
    const size_t index = button ? button->index : 0;
    if (hit == g_win.hot && index == g_win.hot_index) return;
    g_win.hot = hit;
    g_win.hot_index = index;
    InvalidateRect(g_win.wnd, nullptr, FALSE);
}

LRESULT CALLBACK wnd_proc(HWND wnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return g_win.panel ? MA_ACTIVATE : MA_NOACTIVATE; // incoming invites never take the focus
    case WM_SETCURSOR: {
        const bool hand = g_win.hot != Hit::none;
        SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(hand ? IDC_HAND : IDC_ARROW)));
        return TRUE;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CTLCOLOREDIT:
        SetTextColor(reinterpret_cast<HDC>(wparam), COL_TEXT);
        SetBkColor(reinterpret_cast<HDC>(wparam), COL_CARD);
        return reinterpret_cast<LRESULT>(g_win.edit_brush);
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(wnd, &ps);
        paint(dc);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_PRINTCLIENT:
        paint(reinterpret_cast<HDC>(wparam));
        return 0;
    case WM_NCHITTEST: {
        // the title bar can be dragged
        POINT pt{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
        ScreenToClient(wnd, &pt);
        if (pt.y >= 0 && pt.y < px(46) && !button_at(pt)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, wnd, 0 };
        TrackMouseEvent(&track);
        set_hot(button_at({ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) }));
        return 0;
    }
    case WM_MOUSELEAVE:
        set_hot(nullptr);
        return 0;
    case WM_LBUTTONUP: {
        const Button *button = button_at({ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) });
        if (button) {
            const Button copy = *button; // click() may rebuild the list
            click(copy.hit, copy.index);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (g_win.settings) return 0;
        g_win.scroll += GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? -1 : 1;
        layout(false);
        InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) set_panel(false);
        return 0;
    case WM_CLOSE:
        set_panel(false);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wparam, lparam);
}

LRESULT CALLBACK dim_proc(HWND wnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_LBUTTONUP: // a click next to the panel closes it
        set_panel(false);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wparam, lparam);
}

bool game_in_front()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// take over the shared data and show, resize or hide the window if needed
void refresh()
{
    bool changed = false, open_wanted = false;
    {
        const auto now = Clock::now();
        std::lock_guard<std::mutex> lock(g_mutex);
        g_requests.erase(std::remove_if(g_requests.begin(), g_requests.end(),
            [now](const Request &item) { return item.expires < now; }), g_requests.end());

        changed = g_requests.size() != g_win.requests.size() || g_peers.size() != g_win.peers.size() || g_support != g_win.support;
        for (size_t i = 0; !changed && i < g_requests.size(); ++i) {
            changed = g_requests[i].card != g_win.requests[i].card || g_requests[i].friend_id != g_win.requests[i].friend_id || g_requests[i].lobby_id != g_win.requests[i].lobby_id
                || g_requests[i].connect != g_win.requests[i].connect;
        }
        for (size_t i = 0; !changed && i < g_peers.size(); ++i) {
            changed = g_peers[i].id != g_win.peers[i].id || g_peers[i].name != g_win.peers[i].name || g_peers[i].can_join != g_win.peers[i].can_join
                || g_peers[i].together != g_win.peers[i].together;
        }
        if (changed) {
            g_win.requests = g_requests;
            g_win.peers = g_peers;
            g_win.support = g_support;
        }
        const bool german = g_language == "german";
        changed |= german != g_win.german;
        g_win.german = german;

        open_wanted = g_open_wanted;
        g_open_wanted = false;

        const size_t before = g_win.invited.size();
        g_win.invited.erase(std::remove_if(g_win.invited.begin(), g_win.invited.end(),
            [now](const std::pair<uint64_t, Clock::time_point> &item) { return item.second <= now; }), g_win.invited.end());
        changed |= before != g_win.invited.size();
    }

    if (g_win.copied_until != Clock::time_point{} && g_win.copied_until <= Clock::now()) {
        g_win.copied_until = {};
        changed = true;
    }
    if (g_win.panel) {
        std::wstring clock = clock_text();
        if (clock != g_win.clock) {
            g_win.clock = std::move(clock);
            changed = true;
        }
    }

    if (open_wanted) set_panel(true);
    if (!g_win.panel) {
        if (!g_win.requests.empty() && !g_win.visible) show(false);
        else if (g_win.requests.empty() && g_win.visible) hide();
    }
    if (changed && g_win.visible) {
        layout(false);
        InvalidateRect(g_win.wnd, nullptr, FALSE);
    }
}

bool combo_down()
{
    auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
    for (int key : g_keys) {
        if (!down(key)) return false;
    }
    // alt + shift + tab must not count as shift + tab
    for (int key : { VK_SHIFT, VK_CONTROL, VK_MENU }) {
        if (down(key) && std::find(g_keys.begin(), g_keys.end(), key) == g_keys.end()) return false;
    }
    return true;
}

void run()
{
    HMODULE self = nullptr;
    // the thread runs until the process ends, so the dll must stay loaded
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&wnd_proc), &self);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = self;
    wc.lpszClassName = L"GseInviteUi";
    RegisterClassExW(&wc);
    g_win.wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"GSE", WS_POPUP | WS_CLIPCHILDREN,
        0, 0, 10, 10, nullptr, nullptr, self, nullptr);
    if (!g_win.wnd) return;
    g_win.edit_brush = CreateSolidBrush(COL_CARD);
    g_win.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, g_win.wnd, nullptr, self, nullptr);
    SendMessageW(g_win.edit, EM_SETLIMITTEXT, MAX_NAME_LENGTH, 0);

    WNDCLASSEXW dim_class{};
    dim_class.cbSize = sizeof(dim_class);
    dim_class.lpfnWndProc = dim_proc;
    dim_class.hInstance = self;
    dim_class.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    dim_class.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    dim_class.lpszClassName = L"GseInviteUiDim";
    RegisterClassExW(&dim_class);
    g_win.dim = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE, dim_class.lpszClassName,
        L"GSE", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, self, nullptr);
    if (g_win.dim) SetLayeredWindowAttributes(g_win.dim, 0, DIM_ALPHA, LWA_ALPHA);

    // rounded corners on Windows 11, ignored elsewhere
    if (HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        const auto set_attribute = reinterpret_cast<HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD)>(
            reinterpret_cast<void *>(GetProcAddress(dwm, "DwmSetWindowAttribute")));
        const DWORD round_corners = 2; // DWMWCP_ROUND
        if (set_attribute) set_attribute(g_win.wnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round_corners, sizeof(round_corners));
    }

    bool was_down = false;
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return;
            if (msg.hwnd == g_win.edit && msg.message == WM_KEYDOWN && (msg.wParam == VK_ESCAPE || msg.wParam == VK_RETURN)) {
                if (msg.wParam == VK_ESCAPE) set_settings(false);
                else save_profile();
                InvalidateRect(g_win.wnd, nullptr, FALSE);
                continue;
            }
            // the edit control would beep
            if (msg.hwnd == g_win.edit && msg.message == WM_CHAR && (msg.wParam == VK_ESCAPE || msg.wParam == VK_RETURN || msg.wParam == VK_TAB)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const bool is_down = combo_down();
        // nothing is in front for a moment while the focus changes, so this must not reset was_down
        if (is_down && !was_down && game_in_front()) set_panel(!g_win.panel);
        was_down = is_down;
        if (g_win.panel) {
            // don't stay on top of other programs after alt + tab
            if (GetForegroundWindow() == g_win.wnd) g_win.had_focus = true;
            else if (g_win.had_focus && GetForegroundWindow() && !game_in_front()) set_panel(false);
        }
        refresh();
    }
}

// g_mutex must be locked
void add_card(const Request &request)
{
    g_requests.erase(std::remove_if(g_requests.begin(), g_requests.end(), [&request](const Request &item) {
        return item.friend_id == request.friend_id && (item.card == request.card || item.card == Card::online);
    }), g_requests.end());
    if (g_requests.size() >= 3) {
        // drop a note rather than an invite
        auto oldest = std::find_if(g_requests.begin(), g_requests.end(), [](const Request &item) { return item.card == Card::online; });
        if (oldest == g_requests.end() && request.card == Card::online) return;
        g_requests.erase(oldest == g_requests.end() ? g_requests.begin() : oldest);
    }
    g_requests.push_back(request);
}

bool is_web_url(const std::string &url)
{
    auto starts_with = [&url](const char *prefix, size_t length) {
        return url.size() > length && _strnicmp(url.c_str(), prefix, length) == 0;
    };
    return starts_with("https://", 8) || starts_with("http://", 7);
}

int key_code(const std::string &name)
{
    if (name == "shift") return VK_SHIFT;
    if (name == "ctrl") return VK_CONTROL;
    if (name == "alt") return VK_MENU;
    if (name == "tab") return VK_TAB;
    if (name.size() > 2 && name.compare(0, 2, "fn") == 0) {
        const int number = std::atoi(name.c_str() + 2);
        if (number >= 1 && number <= 12) return VK_F1 + number - 1;
    }
    return 0;
}

}

void start(const std::vector<std::string> &keys)
{
    if (g_started) return;
    g_started = true;
    for (const auto &name : keys) {
        const int key = key_code(name);
        if (!key) { // same as the overlay: one unknown key = use the default
            g_keys.clear();
            break;
        }
        if (std::find(g_keys.begin(), g_keys.end(), key) == g_keys.end()) g_keys.push_back(key);
    }
    if (g_keys.empty()) g_keys = { VK_SHIFT, VK_TAB };
    std::thread(run).detach();
}

void open_panel()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_open_wanted = true;
}

void add_request(uint64_t friend_id, const std::string &name, uint64_t lobby_id, const std::string &connect)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    // a new invite replaces the older one of the same player
    add_card({ Card::invite, friend_id, name, lobby_id, connect, Clock::now() + REQUEST_LIFETIME });
}

void add_online(uint64_t friend_id, const std::string &name)
{
    const auto now = Clock::now();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &entry : g_online_shown) {
        if (entry.first != friend_id) continue;
        if (now - entry.second < ONLINE_PAUSE) return;
        entry.second = now;
        if (!g_panel_open) add_card({ Card::online, friend_id, name, 0, {}, now + ONLINE_LIFETIME });
        return;
    }
    g_online_shown.emplace_back(friend_id, now);
    if (!g_panel_open) add_card({ Card::online, friend_id, name, 0, {}, now + ONLINE_LIFETIME });
}

void add_link(const std::string &url)
{
    if (!is_web_url(url)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    add_card({ Card::link, 0, {}, 0, url, Clock::now() + REQUEST_LIFETIME });
}

void open_url(const std::string &url)
{
    if (!is_web_url(url)) return;
    // the shell may need a while, don't block the game
    std::thread([url] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", to_wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(com)) CoUninitialize();
    }).detach();
}

void set_profile(const std::string &name, const std::string &language, uint64_t steam_id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_name = name;
    g_language = language;
    g_steam_id = steam_id;
}

bool is_open()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_panel_open || g_open_wanted;
}

void update(const std::vector<Peer> &peers, Support support)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_peers = peers;
    g_support = support;
}

bool poll(Action &out)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_actions.empty()) return false;
    out = std::move(g_actions.front());
    g_actions.pop_front();
    return true;
}

}

#else // _WIN32

namespace invite_ui {
void start(const std::vector<std::string> &) {}
void add_online(uint64_t, const std::string &) {}
void add_link(const std::string &) {}
void open_url(const std::string &) {}
void set_profile(const std::string &, const std::string &, uint64_t) {}
void open_panel() {}
void add_request(uint64_t, const std::string &, uint64_t, const std::string &) {}
bool is_open() { return false; }
void update(const std::vector<Peer> &, Support) {}
bool poll(Action &) { return false; }
}

#endif // _WIN32
