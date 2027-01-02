#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include "stream_api.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kWindowClass[] = L"FlashCastHostWindow";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kPeersChanged = WM_APP + 2;
constexpr UINT kCallbackError = WM_APP + 3;
constexpr UINT kToggleFullscreen = WM_APP + 4;
constexpr UINT_PTR kStatsTimer = 1;
constexpr UINT kTrayIconId = 1;

constexpr int IDC_PEERS = 1001;
constexpr int IDC_ADDRESS = 1002;
constexpr int IDC_PORT = 1003;
constexpr int IDC_MONITOR = 1004;
constexpr int IDC_PROFILE = 1005;
constexpr int IDC_BITRATE = 1006;
constexpr int IDC_FPS = 1007;
constexpr int IDC_AUDIO = 1008;
constexpr int IDC_STREAM = 1009;
constexpr int IDC_STATUS = 1010;
constexpr int IDC_CODEC = 1011;
constexpr int IDC_RESOLUTION = 1012;
constexpr int IDC_QUICK_GAME = 1013;
constexpr int IDC_QUICK_TV = 1014;

constexpr size_t kGraphSamples = 16;

constexpr COLORREF kBackground = RGB(15, 23, 28);
constexpr COLORREF kPanel = RGB(25, 37, 43);
constexpr COLORREF kPanelEdge = RGB(44, 60, 67);
constexpr COLORREF kText = RGB(230, 239, 238);
constexpr COLORREF kMuted = RGB(142, 163, 165);
constexpr COLORREF kAccent = RGB(53, 214, 176);
constexpr COLORREF kAccentDark = RGB(20, 98, 84);
constexpr COLORREF kStop = RGB(227, 119, 88);
constexpr COLORREF kEditBackground = RGB(12, 20, 24);
constexpr COLORREF kNetworkBar = RGB(96, 170, 255);

struct AppState {
    HWND window = nullptr;
    HWND peers = nullptr;
    HWND address = nullptr;
    HWND port = nullptr;
    HWND monitor = nullptr;
    HWND profile = nullptr;
    HWND bitrate = nullptr;
    HWND codec = nullptr;
    HWND resolution = nullptr;
    HWND fps = nullptr;
    HWND audio = nullptr;
    HWND quick_game = nullptr;
    HWND quick_tv = nullptr;
    HWND hover_button = nullptr;
    HWND stream = nullptr;
    HWND status = nullptr;
    HWND fps_value = nullptr;
    HWND latency_value = nullptr;
    HWND audio_packets_value = nullptr;
    HWND network_value = nullptr;

    HWND lbl_receiver = nullptr;
    HWND lbl_discovered = nullptr;
    HWND lbl_enter = nullptr;
    HWND lbl_capture = nullptr;
    HWND lbl_monitor = nullptr;
    HWND lbl_profile = nullptr;
    HWND lbl_mbps = nullptr;
    HWND lbl_codec = nullptr;
    HWND lbl_resolution = nullptr;
    HWND lbl_fps = nullptr;
    HWND lbl_video_fps = nullptr;
    HWND lbl_latency = nullptr;
    HWND lbl_audio_packets = nullptr;
    HWND lbl_network = nullptr;
    HWND monitor_missing = nullptr;

    RECT left_card{};
    RECT right_card{};
    RECT stats_card{};
    RECT graph_fps_rect{};
    RECT graph_net_rect{};

    bool fullscreen = false;
    LONG_PTR saved_style = 0;
    LONG_PTR saved_exstyle = 0;
    WINDOWPLACEMENT saved_placement{};

    HFONT body_font = nullptr;
    HFONT title_font = nullptr;
    HFONT metric_font = nullptr;
    HBRUSH background_brush = nullptr;
    HBRUSH panel_brush = nullptr;
    HBRUSH edit_brush = nullptr;

    zcs_engine_t engine = nullptr;
    bool streaming = false;
    bool tray_icon_added = false;
    std::mutex peers_mutex;
    std::vector<zcs_peer_info_t> peers_found;
    std::vector<zcs_peer_info_t> displayed_peers;
    std::vector<zcs_monitor_info_t> monitors;
    std::mutex message_mutex;
    std::wstring callback_error;
    uint64_t previous_bytes = 0;
    uint64_t previous_frames = 0;
    ULONGLONG previous_stats_tick = 0;
    std::vector<double> fps_history;
    std::vector<double> network_history;
};

COLORREF Lighten(COLORREF color, int amount) {
    auto clamp = [](int value) { return value < 0 ? 0 : (value > 255 ? 255 : value); };
    return RGB(clamp(GetRValue(color) + amount), clamp(GetGValue(color) + amount),
               clamp(GetBValue(color) + amount));
}

COLORREF Darken(COLORREF color, int amount) {
    return Lighten(color, -amount);
}

void AppendHistory(std::vector<double>* history, double value) {
    history->push_back(value);
    if (history->size() > kGraphSamples) {
        history->erase(history->begin());
    }
}

LRESULT CALLBACK ButtonHoverSubclass(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                     UINT_PTR subclass_id, DWORD_PTR ref_data) {
    auto* state = reinterpret_cast<AppState*>(ref_data);
    switch (message) {
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT track{};
            track.cbSize = sizeof(track);
            track.dwFlags = TME_LEAVE;
            track.hwndTrack = hwnd;
            TrackMouseEvent(&track);
            if (state != nullptr && state->hover_button != hwnd) {
                HWND previous = state->hover_button;
                state->hover_button = hwnd;
                if (previous != nullptr) {
                    InvalidateRect(previous, nullptr, FALSE);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        case WM_MOUSELEAVE:
            if (state != nullptr && state->hover_button == hwnd) {
                state->hover_button = nullptr;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_NCDESTROY:
            if (state != nullptr && state->hover_button == hwnd) {
                state->hover_button = nullptr;
            }
            RemoveWindowSubclass(hwnd, ButtonHoverSubclass, subclass_id);
            break;
        default:
            break;
    }
    return DefSubclassProc(hwnd, message, wparam, lparam);
}

std::wstring Utf8ToWide(const char* text) {
    if (text == nullptr || text[0] == '\0') {
        return {};
    }
    const int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (count <= 1) {
        return {};
    }
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), count);
    result.resize(static_cast<size_t>(count - 1));
    return result;
}

bool WideToUtf8(const wchar_t* text, char* output, int output_size) {
    return text != nullptr && output != nullptr && output_size > 0 && text[0] != L'\0' &&
           WideCharToMultiByte(CP_UTF8, 0, text, -1, output, output_size, nullptr, nullptr) > 0;
}

void SetStatus(AppState* state, const std::wstring& text) {
    if (state != nullptr && state->status != nullptr) {
        SetWindowTextW(state->status, text.c_str());
    }
}

void ZCS_CALL OnPeerDiscovered(const zcs_peer_info_t* peer, void* user_data) {
    auto* state = static_cast<AppState*>(user_data);
    if (state == nullptr || peer == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->peers_mutex);
        const auto existing = std::find_if(state->peers_found.begin(), state->peers_found.end(),
            [peer](const zcs_peer_info_t& item) {
                return item.port == peer->port &&
                       std::strncmp(item.address, peer->address, sizeof(item.address)) == 0;
            });
        if (existing == state->peers_found.end()) {
            state->peers_found.push_back(*peer);
        } else {
            *existing = *peer;
        }
    }
    if (state->window != nullptr) {
        PostMessageW(state->window, kPeersChanged, 0, 0);
    }
}

void ZCS_CALL OnError(zcs_result_t, const char* message, void* user_data) {
    auto* state = static_cast<AppState*>(user_data);
    if (state == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->message_mutex);
        state->callback_error = Utf8ToWide(message);
    }
    if (state->window != nullptr) {
        PostMessageW(state->window, kCallbackError, 0, 0);
    }
}

void ZCS_CALL OnLog(zcs_log_level_t, const char* message, void* user_data) {
    auto* state = static_cast<AppState*>(user_data);
    if (state == nullptr || message == nullptr) {
        return;
    }
    const std::string text(message);
    if (text.find("audio") == std::string::npos && text.find("Audio") == std::string::npos) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->message_mutex);
        state->callback_error = Utf8ToWide(message);
    }
    if (state->window != nullptr) {
        PostMessageW(state->window, kCallbackError, 0, 0);
    }
}

zcs_result_t CreateEngine(AppState* state, const zcs_config_t& config, bool discover) {
    zcs_callbacks_t callbacks{};
    callbacks.struct_size = sizeof(callbacks);
    callbacks.user_data = state;
    callbacks.on_log = OnLog;
    callbacks.on_error = OnError;
    callbacks.on_peer_discovered = OnPeerDiscovered;
    zcs_engine_t engine = nullptr;
    const zcs_result_t result = ZCS_InitEngine(&config, &callbacks, &engine);
    if (result != ZCS_OK) {
        return result;
    }
    state->engine = engine;
    if (discover && ZCS_StartDiscovery(engine) != ZCS_OK) {
        ZCS_DestroyEngine(engine);
        state->engine = nullptr;
        return ZCS_ERR_NETWORK_FAILED;
    }
    return ZCS_OK;
}

void DestroyEngine(AppState* state) {
    if (state == nullptr || state->engine == nullptr) {
        return;
    }
    if (state->streaming) {
        ZCS_StopStream(state->engine);
        state->streaming = false;
    }
    ZCS_StopDiscovery(state->engine);
    ZCS_DestroyEngine(state->engine);
    state->engine = nullptr;
}

zcs_result_t CreateDiscoveryEngine(AppState* state) {
    zcs_config_t config{};
    const zcs_result_t result = ZCS_InitDefaultConfig(&config);
    if (result != ZCS_OK) {
        return result;
    }
    return CreateEngine(state, config, true);
}

HWND CreateControl(DWORD extended_style, const wchar_t* class_name, const wchar_t* text,
                   DWORD style, int x, int y, int width, int height, HWND parent, int id,
                   HFONT font) {
    HWND control = CreateWindowExW(extended_style, class_name, text,
        WS_CHILD | WS_VISIBLE | style, x, y, width, height, parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (control != nullptr && font != nullptr) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    return control;
}

HWND AddLabel(AppState* state, const wchar_t* text, int x, int y, int width, int height) {
    return CreateControl(0, L"STATIC", text, SS_LEFT | SS_CENTERIMAGE,
                         x, y, width, height, state->window, 0, state->body_font);
}

int ClampInt(int value, int low, int high) {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

void MoveControl(HWND control, int x, int y, int width, int height) {
    if (control == nullptr) {
        return;
    }
    SetWindowPos(control, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

void LayoutControls(AppState* state, int width, int height);

void InitializeMonitors(AppState* state) {
    uint32_t count = 0;
    if (ZCS_EnumerateMonitors(nullptr, 0, &count) != ZCS_OK || count == 0) {
        state->monitor_missing = AddLabel(state, L"No desktop monitors detected", 558, 195, 445, 28);
        return;
    }
    state->monitors.resize(count);
    if (ZCS_EnumerateMonitors(state->monitors.data(), count, &count) != ZCS_OK) {
        state->monitors.clear();
        return;
    }
    for (const zcs_monitor_info_t& monitor : state->monitors) {
        wchar_t item[160]{};
        const std::wstring name = Utf8ToWide(monitor.device_name);
        swprintf_s(item, _countof(item), L"%s   %u x %u%s", name.c_str(), monitor.width,
                   monitor.height, monitor.is_primary != 0 ? L"   Primary" : L"");
        const LRESULT index = SendMessageW(state->monitor, CB_ADDSTRING, 0,
                                             reinterpret_cast<LPARAM>(item));
        if (index >= 0) {
            SendMessageW(state->monitor, CB_SETITEMDATA, static_cast<WPARAM>(index), monitor.index);
        }
    }
    if (!state->monitors.empty()) {
        SendMessageW(state->monitor, CB_SETCURSEL, 0, 0);
    }
}

void CreateControls(AppState* state) {
    state->quick_game = CreateControl(0, L"BUTTON", L"Oyun (1080p 60fps H.265)",
        BS_OWNERDRAW | WS_TABSTOP, 450, 16, 235, 34,
        state->window, IDC_QUICK_GAME, state->body_font);
    state->quick_tv = CreateControl(0, L"BUTTON", L"Eski TV (720p 30fps H.264)",
        BS_OWNERDRAW | WS_TABSTOP, 695, 16, 235, 34,
        state->window, IDC_QUICK_TV, state->body_font);
    SetWindowSubclass(state->quick_game, ButtonHoverSubclass, 1,
                      reinterpret_cast<DWORD_PTR>(state));
    SetWindowSubclass(state->quick_tv, ButtonHoverSubclass, 1,
                      reinterpret_cast<DWORD_PTR>(state));

    state->lbl_receiver = AddLabel(state, L"Receiver", 52, 141, 160, 23);
    state->lbl_discovered = AddLabel(state, L"Discovered on your network", 52, 171, 260, 20);
    state->peers = CreateControl(0, L"COMBOBOX", L"Searching for phones and TVs...",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 52, 195, 445, 200,
        state->window, IDC_PEERS, state->body_font);
    state->lbl_enter = AddLabel(state, L"Or enter an address", 52, 235, 220, 20);
    state->address = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
        ES_AUTOHSCROLL | WS_TABSTOP, 52, 260, 325, 34,
        state->window, IDC_ADDRESS, state->body_font);
    SendMessageW(state->address, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"192.168.1.25"));
    state->port = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"47810",
        ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, 391, 260, 106, 34,
        state->window, IDC_PORT, state->body_font);

    state->lbl_capture = AddLabel(state, L"Capture", 558, 141, 160, 23);
    state->lbl_monitor = AddLabel(state, L"Monitor", 558, 171, 120, 20);
    state->monitor = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 558, 195, 445, 200,
        state->window, IDC_MONITOR, state->body_font);
    state->lbl_profile = AddLabel(state, L"Encoding profile", 558, 231, 170, 20);
    state->profile = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 558, 255, 245, 180,
        state->window, IDC_PROFILE, state->body_font);
    SendMessageW(state->profile, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Android TV / Mobile   4:2:0"));
    SendMessageW(state->profile, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"PC Lossless   4:4:4"));
    SendMessageW(state->profile, CB_SETCURSEL, 0, 0);
    state->lbl_mbps = AddLabel(state, L"Mbps", 819, 231, 70, 20);
    state->bitrate = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"15",
        ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, 819, 255, 82, 34,
        state->window, IDC_BITRATE, state->body_font);

    state->lbl_codec = AddLabel(state, L"Codec", 558, 291, 170, 20);
    state->codec = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 558, 315, 445, 150,
        state->window, IDC_CODEC, state->body_font);
    SendMessageW(state->codec, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"H.264 (AVC - En Uyumlu)"));
    SendMessageW(state->codec, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"H.265 (HEVC - Yüksek Sıkıştırma)"));
    SendMessageW(state->codec, CB_SETCURSEL, 0, 0);

    state->lbl_resolution = AddLabel(state, L"Resolution", 558, 351, 170, 20);
    state->resolution = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 558, 375, 245, 180,
        state->window, IDC_RESOLUTION, state->body_font);
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Doğal (Native)"));
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"1920 x 1080 (1080p - Oyun)"));
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"1280 x 720 (720p - TV / Düşük Bant)"));
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"960 x 540 (540p - Ultra Akıcı)"));
    SendMessageW(state->resolution, CB_SETCURSEL, 0, 0);

    state->lbl_fps = AddLabel(state, L"FPS", 816, 351, 60, 20);
    state->fps = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 816, 375, 191, 180,
        state->window, IDC_FPS, state->body_font);
    SendMessageW(state->fps, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"30 FPS (Eski TV / Dengeli)"));
    SendMessageW(state->fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 FPS (Akıcı)"));
    SendMessageW(state->fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120 FPS"));
    SendMessageW(state->fps, CB_SETCURSEL, 1, 0);

    state->audio = CreateControl(0, L"BUTTON", L"Transfer system audio",
        BS_AUTOCHECKBOX | WS_TABSTOP, 558, 415, 260, 28,
        state->window, IDC_AUDIO, state->body_font);
    SendMessageW(state->audio, BM_SETCHECK, BST_CHECKED, 0);
    state->stream = CreateControl(0, L"BUTTON", L"Start stream",
        BS_OWNERDRAW | WS_TABSTOP, 52, 502, 951, 46,
        state->window, IDC_STREAM, state->body_font);
    SetWindowSubclass(state->stream, ButtonHoverSubclass, 1,
                      reinterpret_cast<DWORD_PTR>(state));
    state->status = CreateControl(0, L"STATIC", L"Searching for receivers...",
        SS_LEFT | SS_CENTERIMAGE, 52, 554, 951, 24,
        state->window, IDC_STATUS, state->body_font);

    state->lbl_video_fps = AddLabel(state, L"VIDEO FPS", 52, 600, 160, 18);
    state->lbl_latency = AddLabel(state, L"ENCODE LATENCY", 278, 600, 200, 18);
    state->lbl_audio_packets = AddLabel(state, L"AUDIO PACKETS", 528, 600, 200, 18);
    state->lbl_network = AddLabel(state, L"NETWORK", 758, 600, 160, 18);
    state->fps_value = CreateControl(0, L"STATIC", L"0.0", SS_LEFT | SS_CENTERIMAGE,
        52, 624, 140, 44, state->window, 0, state->metric_font);
    state->latency_value = CreateControl(0, L"STATIC", L"0.00 ms", SS_LEFT | SS_CENTERIMAGE,
        278, 624, 225, 44, state->window, 0, state->metric_font);
    state->audio_packets_value = CreateControl(0, L"STATIC", L"0", SS_LEFT | SS_CENTERIMAGE,
        528, 624, 200, 44, state->window, 0, state->metric_font);
    state->network_value = CreateControl(0, L"STATIC", L"0.00 Mbps", SS_LEFT | SS_CENTERIMAGE,
        758, 624, 140, 44, state->window, 0, state->metric_font);
    InitializeMonitors(state);
    LayoutControls(state, 0, 0);
}

void LayoutControls(AppState* state, int width, int height) {
    if (state == nullptr || state->window == nullptr) {
        return;
    }
    if (width <= 0 || height <= 0) {
        RECT client{};
        GetClientRect(state->window, &client);
        width = client.right;
        height = client.bottom;
    }
    if (width <= 0 || height <= 0) {
        return;
    }

    constexpr int margin = 24;
    constexpr int column_gap = 18;
    const int content_w = std::max(400, width - margin * 2);
    const int left_w = (content_w - column_gap) * 48 / 100;
    const int right_w = content_w - column_gap - left_w;

    constexpr int buttons_left = 276;
    const int buttons_right = std::max(buttons_left + 250, width - margin - 130);
    constexpr int button_gap = 10;
    int button_w = (buttons_right - buttons_left - button_gap) / 2;
    button_w = ClampInt(button_w, 120, 300);
    const int button2_x = buttons_right - button_w;
    const int button1_x = std::max(buttons_left, button2_x - button_gap - button_w);
    MoveControl(state->quick_game, button1_x, 16, button_w, 34);
    MoveControl(state->quick_tv, button2_x, 16, button_w, 34);

    const int stats_bottom = height - 12;
    const int stats_h = ClampInt(height * 15 / 100, 76, 112);
    const int stats_top = stats_bottom - stats_h;
    constexpr int status_h = 24;
    const int status_y = stats_top - 6 - status_h;
    constexpr int stream_h = 46;
    const int stream_y = status_y - 6 - stream_h;
    constexpr int cards_top = 92;
    int cards_bottom = stream_y - 8;
    if (cards_bottom - cards_top < 200) {
        cards_bottom = cards_top + 200;
    }

    const int left_x = margin;
    const int right_x = margin + left_w + column_gap;
    state->left_card = {left_x, cards_top, left_x + left_w, cards_bottom};
    state->right_card = {right_x, cards_top, right_x + right_w, cards_bottom};
    state->stats_card = {margin, stats_top, margin + content_w, stats_bottom};

    const int card_h = cards_bottom - cards_top;

    constexpr int lp = 20;
    const int l_inner_x = left_x + lp;
    const int l_inner_w = left_w - lp * 2;
    const int left_block_h = 146;
    const int left_off = ClampInt((card_h - left_block_h) / 2, 14, 40);
    const int lt = cards_top + left_off;
    MoveControl(state->lbl_receiver, l_inner_x, lt, l_inner_w, 23);
    MoveControl(state->lbl_discovered, l_inner_x, lt + 28, l_inner_w, 20);
    MoveControl(state->peers, l_inner_x, lt + 52, l_inner_w, 200);
    MoveControl(state->lbl_enter, l_inner_x, lt + 88, l_inner_w, 20);
    const int field_y = lt + 112;
    constexpr int field_h = 34;
    const int port_w = ClampInt(l_inner_w * 22 / 100, 72, 110);
    constexpr int field_gap = 14;
    const int address_w = std::max(120, l_inner_w - port_w - field_gap);
    MoveControl(state->address, l_inner_x, field_y, address_w, field_h);
    MoveControl(state->port, l_inner_x + address_w + field_gap, field_y, port_w, field_h);

    constexpr int rp = 20;
    const int r_inner_x = right_x + rp;
    const int r_inner_w = right_w - rp * 2;
    MoveControl(state->lbl_capture, r_inner_x, cards_top + 14, r_inner_w, 22);
    constexpr int audio_h = 28;
    const int rows_start = cards_top + 40;
    const int audio_y = cards_bottom - 14 - audio_h;
    int rows_area = (audio_y - 8) - rows_start;
    if (rows_area < 184) {
        rows_area = 184;
    }
    int row_pitch = rows_area / 4;
    row_pitch = ClampInt(row_pitch, 40, 84);
    const int group_h = row_pitch * 4;
    int group_top = rows_start + std::max(0, (rows_area - group_h) / 2);
    if (group_top + group_h > audio_y - 6) {
        group_top = audio_y - 6 - group_h;
    }
    if (group_top < rows_start) {
        group_top = rows_start;
    }
    const int block_h = ClampInt(row_pitch - 2, 40, 56);
    constexpr int label_h = 18;
    const int label_gap = block_h >= 52 ? 4 : 2;
    const int ctrl_h = std::max(20, block_h - label_h - label_gap);
    auto row_top = [&](int index) {
        return group_top + index * row_pitch + (row_pitch - block_h) / 2;
    };

    const int row0 = row_top(0);
    MoveControl(state->lbl_monitor, r_inner_x, row0, r_inner_w, label_h);
    MoveControl(state->monitor, r_inner_x, row0 + label_h + label_gap, r_inner_w, 200);
    MoveControl(state->monitor_missing, r_inner_x, row0 + label_h + label_gap, r_inner_w, ctrl_h);

    const int row1 = row_top(1);
    const int bitrate_w = ClampInt(r_inner_w / 5, 68, 96);
    constexpr int col_gap = 14;
    const int profile_w = r_inner_w - bitrate_w - col_gap;
    const int bitrate_x = r_inner_x + profile_w + col_gap;
    MoveControl(state->lbl_profile, r_inner_x, row1, profile_w, label_h);
    MoveControl(state->lbl_mbps, bitrate_x, row1, bitrate_w, label_h);
    MoveControl(state->profile, r_inner_x, row1 + label_h + label_gap, profile_w, 180);
    MoveControl(state->bitrate, bitrate_x, row1 + label_h + label_gap, bitrate_w, ctrl_h);

    const int row2 = row_top(2);
    MoveControl(state->lbl_codec, r_inner_x, row2, r_inner_w, label_h);
    MoveControl(state->codec, r_inner_x, row2 + label_h + label_gap, r_inner_w, 150);

    const int row3 = row_top(3);
    const int fps_w = ClampInt(r_inner_w * 42 / 100, 140, 190);
    const int res_w = r_inner_w - fps_w - col_gap;
    const int fps_x = r_inner_x + res_w + col_gap;
    MoveControl(state->lbl_resolution, r_inner_x, row3, res_w, label_h);
    MoveControl(state->lbl_fps, fps_x, row3, fps_w, label_h);
    MoveControl(state->resolution, r_inner_x, row3 + label_h + label_gap, res_w, 180);
    MoveControl(state->fps, fps_x, row3 + label_h + label_gap, fps_w, 180);

    MoveControl(state->audio, r_inner_x, audio_y, r_inner_w, audio_h);

    const int action_x = margin + 24;
    const int action_w = std::max(200, content_w - 48);
    MoveControl(state->stream, action_x, stream_y, action_w, stream_h);
    MoveControl(state->status, action_x, status_y, action_w, status_h);

    constexpr int sp = 16;
    const int label_y = stats_top + 10;
    const int value_y = label_y + 18 + 6;
    const int value_h = ClampInt(stats_h - (value_y - stats_top) - 10, 26, 44);
    constexpr int stat_gap = 16;
    const int col_w = std::max(120, (content_w - sp * 2 - stat_gap * 3) / 4);
    auto col_x = [&](int index) {
        return margin + sp + index * (col_w + stat_gap);
    };
    const int graph_w = ClampInt(col_w * 30 / 100, 44, 88);
    constexpr int graph_gap = 10;
    const int graph_x0 = col_x(0) + col_w - graph_w;
    const int graph_x3 = col_x(3) + col_w - graph_w;
    MoveControl(state->lbl_video_fps, col_x(0), label_y, col_w, 18);
    MoveControl(state->lbl_latency, col_x(1), label_y, col_w, 18);
    MoveControl(state->lbl_audio_packets, col_x(2), label_y, col_w, 18);
    MoveControl(state->lbl_network, col_x(3), label_y, col_w, 18);
    MoveControl(state->fps_value, col_x(0), value_y, col_w - graph_w - graph_gap, value_h);
    MoveControl(state->latency_value, col_x(1), value_y, col_w, value_h);
    MoveControl(state->audio_packets_value, col_x(2), value_y, col_w, value_h);
    MoveControl(state->network_value, col_x(3), value_y, col_w - graph_w - graph_gap, value_h);
    state->graph_fps_rect = {graph_x0, value_y, graph_x0 + graph_w, value_y + value_h};
    state->graph_net_rect = {graph_x3, value_y, graph_x3 + graph_w, value_y + value_h};
}

void ToggleFullscreen(AppState* state) {
    if (state == nullptr || state->window == nullptr) {
        return;
    }
    HWND window = state->window;
    if (!state->fullscreen) {
        state->saved_placement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(window, &state->saved_placement);
        state->saved_style = GetWindowLongPtrW(window, GWL_STYLE);
        state->saved_exstyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info);
        const RECT& monitor = info.rcMonitor;
        const LONG_PTR style = (state->saved_style &
            ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
                                   WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP;
        SetWindowLongPtrW(window, GWL_STYLE, style);
        SetWindowLongPtrW(window, GWL_EXSTYLE,
            state->saved_exstyle & ~static_cast<LONG_PTR>(WS_EX_WINDOWEDGE |
                WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME));
        SetWindowPos(window, HWND_TOP, monitor.left, monitor.top,
            monitor.right - monitor.left, monitor.bottom - monitor.top,
            SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        state->fullscreen = true;
    } else {
        state->fullscreen = false;
        SetWindowLongPtrW(window, GWL_STYLE, state->saved_style);
        SetWindowLongPtrW(window, GWL_EXSTYLE, state->saved_exstyle);
        SetWindowPlacement(window, &state->saved_placement);
        SetWindowPos(window, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    RECT client{};
    GetClientRect(window, &client);
    LayoutControls(state, client.right, client.bottom);
    InvalidateRect(window, nullptr, TRUE);
}

void DrawPanel(HDC dc, HBRUSH brush, HPEN pen, int left, int top, int right, int bottom) {
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    RoundRect(dc, left, top, right, bottom, 18, 18);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
}

void DrawMiniGraph(HDC dc, int left, int top, int right, int bottom,
                   const std::vector<double>& samples, double scale, COLORREF bar_color) {
    HBRUSH bg = CreateSolidBrush(kEditBackground);
    HPEN border = CreatePen(PS_SOLID, 1, kPanelEdge);
    HGDIOBJ old_brush = SelectObject(dc, bg);
    HGDIOBJ old_pen = SelectObject(dc, border);
    RoundRect(dc, left, top, right, bottom, 10, 10);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(border);
    DeleteObject(bg);

    const int inner_left = left + 5;
    const int inner_right = right - 5;
    const int inner_top = top + 5;
    const int inner_bottom = bottom - 5;
    const int inner_width = inner_right - inner_left;
    const int inner_height = inner_bottom - inner_top;
    if (inner_width <= 0 || inner_height <= 0) {
        return;
    }

    HPEN baseline = CreatePen(PS_SOLID, 1, kPanelEdge);
    HGDIOBJ old_base = SelectObject(dc, baseline);
    MoveToEx(dc, inner_left, inner_bottom, nullptr);
    LineTo(dc, inner_right, inner_bottom);
    SelectObject(dc, old_base);
    DeleteObject(baseline);

    const int slots = static_cast<int>(kGraphSamples);
    const int slot_width = inner_width / slots;
    if (slot_width <= 0) {
        return;
    }
    const int bar_width = slot_width > 2 ? slot_width - 1 : 1;
    HBRUSH bar_brush = CreateSolidBrush(bar_color);
    HGDIOBJ old_bar = SelectObject(dc, bar_brush);
    const int count = static_cast<int>(samples.size());
    for (int i = 0; i < count; ++i) {
        const double value = samples[static_cast<size_t>(i)];
        if (value <= 0.0) {
            continue;
        }
        double ratio = scale > 0.0 ? value / scale : 0.0;
        if (ratio > 1.0) {
            ratio = 1.0;
        }
        int height = static_cast<int>(ratio * inner_height);
        if (height < 2) {
            height = 2;
        }
        if (height > inner_height) {
            height = inner_height;
        }
        const int slot = slots - count + i;
        const int x = inner_left + slot * slot_width;
        RECT bar{x, inner_bottom - height, x + bar_width, inner_bottom};
        FillRect(dc, &bar, bar_brush);
    }
    SelectObject(dc, old_bar);
    DeleteObject(bar_brush);
}

void DrawWindow(AppState* state, HDC dc) {
    constexpr int margin = 24;
    RECT client{};
    GetClientRect(state->window, &client);
    FillRect(dc, &client, state->background_brush);
    HPEN pen = CreatePen(PS_SOLID, 1, kPanelEdge);
    DrawPanel(dc, state->panel_brush, pen, state->left_card.left, state->left_card.top,
              state->left_card.right, state->left_card.bottom);
    DrawPanel(dc, state->panel_brush, pen, state->right_card.left, state->right_card.top,
              state->right_card.right, state->right_card.bottom);
    DrawPanel(dc, state->panel_brush, pen, state->stats_card.left, state->stats_card.top,
              state->stats_card.right, state->stats_card.bottom);
    DeleteObject(pen);

    double network_scale = 10.0;
    for (const double value : state->network_history) {
        if (value > network_scale) {
            network_scale = value;
        }
    }
    if (state->graph_fps_rect.right > state->graph_fps_rect.left) {
        DrawMiniGraph(dc, state->graph_fps_rect.left, state->graph_fps_rect.top,
                      state->graph_fps_rect.right, state->graph_fps_rect.bottom,
                      state->fps_history, 120.0, kAccent);
    }
    if (state->graph_net_rect.right > state->graph_net_rect.left) {
        DrawMiniGraph(dc, state->graph_net_rect.left, state->graph_net_rect.top,
                      state->graph_net_rect.right, state->graph_net_rect.bottom,
                      state->network_history, network_scale, kNetworkBar);
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, kText);
    HGDIOBJ old_font = SelectObject(dc, state->title_font);
    TextOutW(dc, margin + 10, 20, L"FlashCast Host", 14);
    SelectObject(dc, state->body_font);
    SetTextColor(dc, kMuted);
    RECT subtitle{margin + 12, 56, client.right - margin, 78};
    DrawTextW(dc, L"LIVE DESKTOP TRANSMITTER", -1, &subtitle, DT_LEFT | DT_SINGLELINE);
    SetTextColor(dc, state->streaming ? kAccent : kMuted);
    const wchar_t* mode = state->streaming ? L"STREAMING" : L"READY";
    const int mode_length = static_cast<int>(wcslen(mode));
    SIZE mode_size{};
    GetTextExtentPoint32W(dc, mode, mode_length, &mode_size);
    const int center_y = 33;
    const int text_x = client.right - margin - mode_size.cx;
    const int text_y = center_y - mode_size.cy / 2;
    TextOutW(dc, text_x, text_y, mode, mode_length);
    constexpr int dot_size = 14;
    const int dot_left = text_x - 8 - dot_size;
    const int dot_top = center_y - dot_size / 2;
    HBRUSH dot = CreateSolidBrush(state->streaming ? kAccent : kAccentDark);
    HGDIOBJ old_brush = SelectObject(dc, dot);
    Ellipse(dc, dot_left, dot_top, dot_left + dot_size, dot_top + dot_size);
    SelectObject(dc, old_brush);
    DeleteObject(dot);
    SelectObject(dc, old_font);
}

void AddTrayIcon(AppState* state) {
    if (state->tray_icon_added) {
        return;
    }
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = state->window;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = kTrayMessage;
    data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(data.szTip, _countof(data.szTip), L"FlashCast Host");
    state->tray_icon_added = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (state->tray_icon_added) {
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
    }
}

void RemoveTrayIcon(AppState* state) {
    if (!state->tray_icon_added) {
        return;
    }
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = state->window;
    data.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &data);
    state->tray_icon_added = false;
}

void ShowTrayMenu(AppState* state) {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    AppendMenuW(menu, MF_STRING, 1, L"Open FlashCast Host");
    AppendMenuW(menu, state->streaming ? MF_STRING : MF_STRING | MF_GRAYED,
                2, L"Stop stream");
    AppendMenuW(menu, MF_STRING, 3, L"Exit");
    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(state->window);
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                        point.x, point.y, 0, state->window, nullptr);
    DestroyMenu(menu);
    if (command == 1) {
        ShowWindow(state->window, SW_RESTORE);
        SetForegroundWindow(state->window);
    } else if (command == 2 && state->streaming) {
        SendMessageW(state->window, WM_COMMAND, MAKEWPARAM(IDC_STREAM, BN_CLICKED),
                     reinterpret_cast<LPARAM>(state->stream));
    } else if (command == 3) {
        DestroyWindow(state->window);
    }
}

void RefreshPeerList(AppState* state) {
    wchar_t current_address[ZCS_MAX_ADDRESS_LENGTH]{};
    GetWindowTextW(state->address, current_address, _countof(current_address));
    std::vector<zcs_peer_info_t> peers;
    {
        std::lock_guard<std::mutex> lock(state->peers_mutex);
        peers = state->peers_found;
    }
    state->displayed_peers = peers;
    SendMessageW(state->peers, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < peers.size(); ++i) {
        const std::wstring name = Utf8ToWide(peers[i].name);
        const std::wstring address = Utf8ToWide(peers[i].address);
        wchar_t label[192]{};
        swprintf_s(label, _countof(label), L"%s   %s:%u", name.c_str(), address.c_str(), peers[i].port);
        SendMessageW(state->peers, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    }
    if (peers.empty()) {
        return;
    }
    LRESULT selection = -1;
    for (size_t i = 0; i < peers.size(); ++i) {
        if (Utf8ToWide(peers[i].address) == current_address) {
            selection = static_cast<LRESULT>(i);
            break;
        }
    }
    if (selection < 0 && current_address[0] == L'\0') {
        selection = 0;
        SetWindowTextW(state->address, Utf8ToWide(peers.front().address).c_str());
        wchar_t port_text[16]{};
        swprintf_s(port_text, _countof(port_text), L"%u", peers.front().port);
        SetWindowTextW(state->port, port_text);
    }
    SendMessageW(state->peers, CB_SETCURSEL,
                 selection < 0 ? static_cast<WPARAM>(-1) : static_cast<WPARAM>(selection), 0);
    SetStatus(state, L"Receiver found. Select it or enter an address manually.");
}

bool ReadConfigFromControls(AppState* state, zcs_config_t* config) {
    if (ZCS_InitDefaultConfig(config) != ZCS_OK) {
        return false;
    }
    const LRESULT monitor_selection = SendMessageW(state->monitor, CB_GETCURSEL, 0, 0);
    if (monitor_selection < 0 || static_cast<size_t>(monitor_selection) >= state->monitors.size()) {
        SetStatus(state, L"Select an available monitor.");
        return false;
    }
    config->monitor_index = state->monitors[static_cast<size_t>(monitor_selection)].index;
    config->profile = SendMessageW(state->profile, CB_GETCURSEL, 0, 0) == 1
        ? ZCS_PROFILE_LOSSLESS_PC : ZCS_PROFILE_COMPAT_420;
    const LRESULT codec_selection = SendMessageW(state->codec, CB_GETCURSEL, 0, 0);
    config->codec = codec_selection == 1 ? ZCS_CODEC_HEVC : ZCS_CODEC_H264;
    const LRESULT resolution_selection = SendMessageW(state->resolution, CB_GETCURSEL, 0, 0);
    if (resolution_selection == 1) {
        config->target_width = 1920;
        config->target_height = 1080;
    } else if (resolution_selection == 2) {
        config->target_width = 1280;
        config->target_height = 720;
    } else if (resolution_selection == 3) {
        config->target_width = 960;
        config->target_height = 540;
    } else {
        config->target_width = 0;
        config->target_height = 0;
    }
    const LRESULT fps_selection = SendMessageW(state->fps, CB_GETCURSEL, 0, 0);
    config->fps = fps_selection == 0 ? 30u : (fps_selection == 2 ? 120u : 60u);

    wchar_t bitrate_text[16]{};
    GetWindowTextW(state->bitrate, bitrate_text, _countof(bitrate_text));
    const long bitrate_mbps = wcstol(bitrate_text, nullptr, 10);
    if (bitrate_mbps < 1 || bitrate_mbps > 1000) {
        SetStatus(state, L"Bitrate must be between 1 and 1000 Mbps.");
        return false;
    }
    config->bitrate_kbps = static_cast<uint32_t>(bitrate_mbps * 1000);
    config->enable_audio = SendMessageW(state->audio, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1u : 0u;

    wchar_t address[ZCS_MAX_ADDRESS_LENGTH]{};
    GetWindowTextW(state->address, address, _countof(address));
    if (!WideToUtf8(address, config->target_address, sizeof(config->target_address))) {
        SetStatus(state, L"Choose a receiver or enter its address.");
        return false;
    }
    wchar_t port_text[16]{};
    GetWindowTextW(state->port, port_text, _countof(port_text));
    const long port = wcstol(port_text, nullptr, 10);
    if (port < 1 || port > 65535) {
        SetStatus(state, L"Port must be between 1 and 65535.");
        return false;
    }
    config->target_port = static_cast<uint16_t>(port);
    return true;
}

void SetSettingsEnabled(AppState* state, bool enabled) {
    EnableWindow(state->peers, enabled);
    EnableWindow(state->address, enabled);
    EnableWindow(state->port, enabled);
    EnableWindow(state->monitor, enabled);
    EnableWindow(state->profile, enabled);
    EnableWindow(state->bitrate, enabled);
    EnableWindow(state->codec, enabled);
    EnableWindow(state->resolution, enabled);
    EnableWindow(state->fps, enabled);
    EnableWindow(state->audio, enabled);
    EnableWindow(state->quick_game, enabled);
    EnableWindow(state->quick_tv, enabled);
    if (!enabled && state->hover_button != nullptr) {
        HWND hovered = state->hover_button;
        state->hover_button = nullptr;
        InvalidateRect(hovered, nullptr, FALSE);
    }
}

void ApplyQuickProfile(AppState* state, bool game) {
    if (state->streaming) {
        return;
    }
    SendMessageW(state->profile, CB_SETCURSEL, 0, 0);
    if (game) {
        SendMessageW(state->codec, CB_SETCURSEL, 1, 0);
        SendMessageW(state->resolution, CB_SETCURSEL, 1, 0);
        SendMessageW(state->fps, CB_SETCURSEL, 1, 0);
        SetWindowTextW(state->bitrate, L"30");
        SetStatus(state, L"Oyun profili hazır: 1920x1080 60 FPS H.265 (30 Mbps).");
    } else {
        SendMessageW(state->codec, CB_SETCURSEL, 0, 0);
        SendMessageW(state->resolution, CB_SETCURSEL, 2, 0);
        SendMessageW(state->fps, CB_SETCURSEL, 0, 0);
        SetWindowTextW(state->bitrate, L"12");
        SetStatus(state, L"Eski TV profili hazır: 1280x720 30 FPS H.264 (12 Mbps).");
    }
}

void StartStream(AppState* state) {
    zcs_config_t config{};
    if (!ReadConfigFromControls(state, &config)) {
        return;
    }
    DestroyEngine(state);
    if (CreateEngine(state, config, false) != ZCS_OK) {
        SetStatus(state, L"Could not initialize the stream engine.");
        CreateDiscoveryEngine(state);
        return;
    }
    if (ZCS_StartStream(state->engine) != ZCS_OK) {
        char error[ZCS_MAX_ERROR_LENGTH]{};
        ZCS_GetLastError(state->engine, error, sizeof(error));
        const std::wstring message = Utf8ToWide(error);
        SetStatus(state, message.empty() ? L"Stream could not start." : message);
        DestroyEngine(state);
        CreateDiscoveryEngine(state);
        return;
    }
    state->streaming = true;
    SetWindowTextW(state->stream, L"Stop stream");
    SetSettingsEnabled(state, false);
    SetStatus(state, L"Live stream is running.");
    InvalidateRect(state->window, nullptr, FALSE);
}

void StopStream(AppState* state) {
    DestroyEngine(state);
    SetWindowTextW(state->stream, L"Start stream");
    SetSettingsEnabled(state, true);
    state->previous_bytes = 0;
    state->previous_frames = 0;
    state->previous_stats_tick = 0;
    state->fps_history.clear();
    state->network_history.clear();
    if (CreateDiscoveryEngine(state) == ZCS_OK) {
        SetStatus(state, L"Searching for receivers...");
    } else {
        SetStatus(state, L"Stream stopped. Receiver discovery could not restart.");
    }
    InvalidateRect(state->window, nullptr, FALSE);
}

void UpdateStats(AppState* state) {
    if (state->engine == nullptr) {
        return;
    }
    zcs_stats_t stats{};
    zcs_audio_stats_t audio_stats{};
    if (ZCS_GetStats(state->engine, &stats) != ZCS_OK ||
        ZCS_GetAudioStats(state->engine, &audio_stats) != ZCS_OK) {
        return;
    }
    wchar_t text[64]{};
    swprintf_s(text, _countof(text), L"%.1f", state->streaming ? stats.encode_fps : 0.0);
    SetWindowTextW(state->fps_value, text);
    swprintf_s(text, _countof(text), L"%.2f ms", state->streaming ? stats.encode_latency_ms : 0.0);
    SetWindowTextW(state->latency_value, text);
    swprintf_s(text, _countof(text), L"%llu", static_cast<unsigned long long>(audio_stats.packets_sent));
    SetWindowTextW(state->audio_packets_value, text);

    const ULONGLONG now = GetTickCount64();
    const uint64_t bytes = stats.bytes_sent + audio_stats.bytes_sent;
    double mbps = stats.send_bandwidth_mbps;
    double live_fps = state->streaming ? stats.encode_fps : 0.0;
    if (state->previous_stats_tick != 0 && now > state->previous_stats_tick) {
        const double seconds = static_cast<double>(now - state->previous_stats_tick) / 1000.0;
        const uint64_t delta_bytes =
            bytes >= state->previous_bytes ? bytes - state->previous_bytes : 0;
        mbps = static_cast<double>(delta_bytes) * 8.0 / seconds / 1000000.0;
        if (state->streaming && seconds > 0.0) {
            const uint64_t delta_frames =
                stats.frames_encoded >= state->previous_frames
                    ? stats.frames_encoded - state->previous_frames
                    : 0;
            live_fps = static_cast<double>(delta_frames) / seconds;
        }
    }
    state->previous_stats_tick = now;
    state->previous_bytes = bytes;
    state->previous_frames = stats.frames_encoded;
    AppendHistory(&state->fps_history, state->streaming ? live_fps : 0.0);
    AppendHistory(&state->network_history, state->streaming ? mbps : 0.0);
    if (state->window != nullptr) {
        RECT graph_region{};
        if (UnionRect(&graph_region, &state->graph_fps_rect, &state->graph_net_rect)) {
            InflateRect(&graph_region, 2, 2);
            InvalidateRect(state->window, &graph_region, FALSE);
        }
    }
    swprintf_s(text, _countof(text), L"%.2f Mbps", mbps);
    SetWindowTextW(state->network_value, text);

    std::wstring callback_error;
    {
        std::lock_guard<std::mutex> lock(state->message_mutex);
        callback_error.swap(state->callback_error);
    }
    if (!callback_error.empty()) {
        SetStatus(state, callback_error);
    }
}

void Cleanup(AppState* state) {
    KillTimer(state->window, kStatsTimer);
    DestroyEngine(state);
    RemoveTrayIcon(state);
    if (state->body_font != nullptr) DeleteObject(state->body_font);
    if (state->title_font != nullptr) DeleteObject(state->title_font);
    if (state->metric_font != nullptr) DeleteObject(state->metric_font);
    if (state->background_brush != nullptr) DeleteObject(state->background_brush);
    if (state->panel_brush != nullptr) DeleteObject(state->panel_brush);
    if (state->edit_brush != nullptr) DeleteObject(state->edit_brush);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        state = static_cast<AppState*>(create->lpCreateParams);
        state->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (state == nullptr) {
        return DefWindowProcW(window, message, wparam, lparam);
    }
    switch (message) {
        case WM_CREATE:
            CreateControls(state);
            if (CreateDiscoveryEngine(state) != ZCS_OK) {
                SetStatus(state, L"Discovery could not start. Check your network connection.");
            }
            SetTimer(window, kStatsTimer, 250, nullptr);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window, &paint);
            DrawWindow(state, dc);
            EndPaint(window, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wparam);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, kText);
            return reinterpret_cast<LRESULT>(state->background_brush);
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(wparam);
            SetBkColor(dc, kEditBackground);
            SetTextColor(dc, kText);
            return reinterpret_cast<LRESULT>(state->edit_brush);
        }
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wparam);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, kText);
            return reinterpret_cast<LRESULT>(state->background_brush);
        }
        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            if (item->CtlID == IDC_STREAM || item->CtlID == IDC_QUICK_GAME ||
                item->CtlID == IDC_QUICK_TV) {
                const bool disabled = (item->itemState & ODS_DISABLED) != 0;
                const bool pressed = (item->itemState & ODS_SELECTED) != 0;
                const bool hover = !disabled && state->hover_button == item->hwndItem;
                COLORREF fill = kAccent;
                COLORREF border = kAccent;
                COLORREF text_color = RGB(10, 28, 27);
                if (item->CtlID == IDC_STREAM) {
                    const COLORREF base = state->streaming ? kStop : kAccent;
                    fill = disabled ? RGB(40, 58, 58)
                                    : (pressed ? Darken(base, 18)
                                               : (hover ? Lighten(base, 28) : base));
                    border = fill;
                    text_color = state->streaming ? RGB(34, 13, 9) : RGB(10, 28, 27);
                } else if (disabled) {
                    fill = RGB(22, 32, 36);
                    border = RGB(40, 52, 56);
                    text_color = kMuted;
                } else if (pressed) {
                    fill = RGB(20, 62, 58);
                    border = kAccent;
                    text_color = RGB(235, 255, 250);
                } else if (hover) {
                    fill = RGB(30, 82, 76);
                    border = kAccent;
                    text_color = RGB(235, 255, 250);
                } else {
                    fill = RGB(23, 42, 47);
                    border = RGB(48, 78, 80);
                    text_color = kText;
                }
                HBRUSH brush = CreateSolidBrush(fill);
                HPEN pen = CreatePen(PS_SOLID, 1, border);
                HGDIOBJ old_brush = SelectObject(item->hDC, brush);
                HGDIOBJ old_pen = SelectObject(item->hDC, pen);
                const int height = item->rcItem.bottom - item->rcItem.top;
                const int radius = height >= 50 ? 18 : 14;
                RoundRect(item->hDC, item->rcItem.left, item->rcItem.top,
                          item->rcItem.right, item->rcItem.bottom, radius, radius);
                SetBkMode(item->hDC, TRANSPARENT);
                SetTextColor(item->hDC, text_color);
                const wchar_t* caption = L"";
                if (item->CtlID == IDC_STREAM) {
                    caption = state->streaming ? L"Stop stream" : L"Start stream";
                } else if (item->CtlID == IDC_QUICK_GAME) {
                    caption = L"Oyun (1080p 60fps H.265)";
                } else {
                    caption = L"Eski TV (720p 30fps H.264)";
                }
                HFONT font = item->CtlID == IDC_STREAM ? state->title_font : state->body_font;
                HGDIOBJ old_font = SelectObject(item->hDC, font);
                RECT text_rect = item->rcItem;
                DrawTextW(item->hDC, caption, -1, &text_rect,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(item->hDC, old_font);
                SelectObject(item->hDC, old_pen);
                SelectObject(item->hDC, old_brush);
                DeleteObject(pen);
                DeleteObject(brush);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND:
            if (LOWORD(wparam) == IDC_STREAM && HIWORD(wparam) == BN_CLICKED) {
                if (state->streaming) StopStream(state);
                else StartStream(state);
                return 0;
            }
            if (LOWORD(wparam) == IDC_QUICK_GAME && HIWORD(wparam) == BN_CLICKED) {
                ApplyQuickProfile(state, true);
                return 0;
            }
            if (LOWORD(wparam) == IDC_QUICK_TV && HIWORD(wparam) == BN_CLICKED) {
                ApplyQuickProfile(state, false);
                return 0;
            }
            if (LOWORD(wparam) == IDC_PEERS && HIWORD(wparam) == CBN_SELCHANGE) {
                const LRESULT selection = SendMessageW(state->peers, CB_GETCURSEL, 0, 0);
                if (selection >= 0 && static_cast<size_t>(selection) < state->displayed_peers.size()) {
                    const zcs_peer_info_t& peer = state->displayed_peers[static_cast<size_t>(selection)];
                    SetWindowTextW(state->address, Utf8ToWide(peer.address).c_str());
                    wchar_t port[16]{};
                    swprintf_s(port, _countof(port), L"%u", peer.port);
                    SetWindowTextW(state->port, port);
                }
                return 0;
            }
            break;
        case WM_TIMER:
            if (wparam == kStatsTimer) UpdateStats(state);
            return 0;
        case kPeersChanged:
            RefreshPeerList(state);
            return 0;
        case kCallbackError:
            UpdateStats(state);
            return 0;
        case kToggleFullscreen:
            ToggleFullscreen(state);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
            if (info != nullptr && !state->fullscreen) {
                info->ptMinTrackSize.x = 880;
                info->ptMinTrackSize.y = 560;
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wparam == VK_F11) {
                ToggleFullscreen(state);
                return 0;
            }
            break;
        case WM_SIZE:
            if (wparam == SIZE_MINIMIZED) {
                AddTrayIcon(state);
                ShowWindow(window, SW_HIDE);
            } else {
                RemoveTrayIcon(state);
                LayoutControls(state, LOWORD(lparam), HIWORD(lparam));
                InvalidateRect(window, nullptr, TRUE);
            }
            return 0;
        case kTrayMessage: {
            const UINT tray_event = LOWORD(lparam);
            if (tray_event == WM_LBUTTONDBLCLK || tray_event == NIN_SELECT ||
                lparam == WM_LBUTTONDBLCLK) {
                ShowWindow(window, SW_RESTORE);
                SetForegroundWindow(window);
            } else if (tray_event == WM_RBUTTONUP || tray_event == WM_CONTEXTMENU ||
                       lparam == WM_RBUTTONUP) {
                ShowTrayMenu(state);
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            Cleanup(state);
            PostQuitMessage(0);
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show_command) {
    INITCOMMONCONTROLSEX controls{};
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&controls);

    AppState state{};
    state.body_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    state.title_font = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI Semibold");
    state.metric_font = CreateFontW(-27, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Bahnschrift");
    state.background_brush = CreateSolidBrush(kBackground);
    state.panel_brush = CreateSolidBrush(kPanel);
    state.edit_brush = CreateSolidBrush(kEditBackground);

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    window_class.hbrBackground = state.background_brush;
    window_class.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&window_class)) {
        return 1;
    }

    constexpr DWORD window_style = WS_OVERLAPPEDWINDOW;
    RECT bounds{0, 0, 1052, 810};
    AdjustWindowRect(&bounds, window_style, FALSE);
    HWND window = CreateWindowExW(0, kWindowClass, L"FlashCast Host",
        window_style | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
        bounds.right - bounds.left, bounds.bottom - bounds.top,
        nullptr, nullptr, instance, &state);
    if (window == nullptr) {
        return 2;
    }
    ShowWindow(window, show_command);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_KEYDOWN && message.wParam == VK_F11) {
            HWND root = GetAncestor(message.hwnd, GA_ROOT);
            if (root != nullptr) {
                SendMessageW(root, kToggleFullscreen, 0, 0);
            }
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
