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

constexpr COLORREF kBackground = RGB(15, 23, 28);
constexpr COLORREF kPanel = RGB(25, 37, 43);
constexpr COLORREF kPanelEdge = RGB(44, 60, 67);
constexpr COLORREF kText = RGB(230, 239, 238);
constexpr COLORREF kMuted = RGB(142, 163, 165);
constexpr COLORREF kAccent = RGB(53, 214, 176);
constexpr COLORREF kAccentDark = RGB(20, 98, 84);
constexpr COLORREF kStop = RGB(227, 119, 88);
constexpr COLORREF kEditBackground = RGB(12, 20, 24);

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
    HWND stream = nullptr;
    HWND status = nullptr;
    HWND fps_value = nullptr;
    HWND latency_value = nullptr;
    HWND audio_packets_value = nullptr;
    HWND network_value = nullptr;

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
    ULONGLONG previous_stats_tick = 0;
};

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

void AddLabel(AppState* state, const wchar_t* text, int x, int y, int width, int height) {
    CreateControl(0, L"STATIC", text, SS_LEFT | SS_CENTERIMAGE,
                  x, y, width, height, state->window, 0, state->body_font);
}

void InitializeMonitors(AppState* state) {
    uint32_t count = 0;
    if (ZCS_EnumerateMonitors(nullptr, 0, &count) != ZCS_OK || count == 0) {
        AddLabel(state, L"No desktop monitors detected", 558, 195, 445, 28);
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
    AddLabel(state, L"Receiver", 52, 141, 160, 23);
    AddLabel(state, L"Discovered on your network", 52, 171, 260, 20);
    state->peers = CreateControl(0, L"COMBOBOX", L"Searching for phones and TVs...",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 52, 195, 445, 220,
        state->window, IDC_PEERS, state->body_font);
    AddLabel(state, L"Or enter an address", 52, 235, 220, 20);
    state->address = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
        ES_AUTOHSCROLL | WS_TABSTOP, 52, 260, 325, 34,
        state->window, IDC_ADDRESS, state->body_font);
    SendMessageW(state->address, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"192.168.1.25"));
    state->port = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"47810",
        ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, 391, 260, 106, 34,
        state->window, IDC_PORT, state->body_font);

    AddLabel(state, L"Capture", 558, 141, 160, 23);
    AddLabel(state, L"Monitor", 558, 171, 120, 20);
    state->monitor = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 558, 195, 445, 220,
        state->window, IDC_MONITOR, state->body_font);
    AddLabel(state, L"Encoding profile", 558, 231, 170, 20);
    state->profile = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 558, 255, 245, 180,
        state->window, IDC_PROFILE, state->body_font);
    SendMessageW(state->profile, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Android TV / Mobile   4:2:0"));
    SendMessageW(state->profile, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"PC Lossless   4:4:4"));
    SendMessageW(state->profile, CB_SETCURSEL, 0, 0);
    AddLabel(state, L"Mbps", 819, 231, 70, 20);
    state->bitrate = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", L"15",
        ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, 819, 255, 82, 34,
        state->window, IDC_BITRATE, state->body_font);

    AddLabel(state, L"Codec", 558, 291, 170, 20);
    state->codec = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 558, 315, 445, 150,
        state->window, IDC_CODEC, state->body_font);
    SendMessageW(state->codec, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"H.264 (AVC - En Uyumlu)"));
    SendMessageW(state->codec, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"H.265 (HEVC - Yüksek Sıkıştırma)"));
    SendMessageW(state->codec, CB_SETCURSEL, 0, 0);

    AddLabel(state, L"Resolution", 558, 351, 170, 20);
    state->resolution = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 558, 375, 245, 180,
        state->window, IDC_RESOLUTION, state->body_font);
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Doğal (Native)"));
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"1280 x 720 (720p - TV / Düşük Bant)"));
    SendMessageW(state->resolution, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"960 x 540 (540p - Ultra Akıcı)"));
    SendMessageW(state->resolution, CB_SETCURSEL, 0, 0);

    AddLabel(state, L"FPS", 816, 351, 60, 20);
    state->fps = CreateControl(0, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 816, 375, 191, 180,
        state->window, IDC_FPS, state->body_font);
    SendMessageW(state->fps, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"30 FPS (Eski TV / Dengeli)"));
    SendMessageW(state->fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 FPS (Akıcı)"));
    SendMessageW(state->fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120 FPS"));
    SendMessageW(state->fps, CB_SETCURSEL, 1, 0);

    state->audio = CreateControl(0, L"BUTTON", L"Transfer system audio",
        BS_AUTOCHECKBOX | WS_TABSTOP, 558, 415, 260, 30,
        state->window, IDC_AUDIO, state->body_font);
    SendMessageW(state->audio, BM_SETCHECK, BST_CHECKED, 0);
    state->stream = CreateControl(0, L"BUTTON", L"Start stream",
        BS_OWNERDRAW | WS_TABSTOP, 52, 502, 951, 58,
        state->window, IDC_STREAM, state->body_font);
    state->status = CreateControl(0, L"STATIC", L"Searching for receivers...",
        SS_LEFT | SS_CENTERIMAGE, 52, 577, 951, 26,
        state->window, IDC_STATUS, state->body_font);

    AddLabel(state, L"VIDEO FPS", 52, 647, 160, 20);
    AddLabel(state, L"ENCODE LATENCY", 298, 647, 200, 20);
    AddLabel(state, L"AUDIO PACKETS", 558, 647, 200, 20);
    AddLabel(state, L"NETWORK", 819, 647, 160, 20);
    state->fps_value = CreateControl(0, L"STATIC", L"0.0", SS_LEFT | SS_CENTERIMAGE,
        52, 672, 210, 46, state->window, 0, state->metric_font);
    state->latency_value = CreateControl(0, L"STATIC", L"0.00 ms", SS_LEFT | SS_CENTERIMAGE,
        298, 672, 230, 46, state->window, 0, state->metric_font);
    state->audio_packets_value = CreateControl(0, L"STATIC", L"0", SS_LEFT | SS_CENTERIMAGE,
        558, 672, 210, 46, state->window, 0, state->metric_font);
    state->network_value = CreateControl(0, L"STATIC", L"0.00 Mbps", SS_LEFT | SS_CENTERIMAGE,
        819, 672, 184, 46, state->window, 0, state->metric_font);
    AddLabel(state, L"Discovery remains active until you start a stream.",
             52, 756, 800, 24);
    InitializeMonitors(state);
}

void DrawPanel(HDC dc, HBRUSH brush, HPEN pen, int left, int top, int right, int bottom) {
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    RoundRect(dc, left, top, right, bottom, 8, 8);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
}

void DrawWindow(AppState* state, HDC dc) {
    RECT client{};
    GetClientRect(state->window, &client);
    FillRect(dc, &client, state->background_brush);
    HPEN pen = CreatePen(PS_SOLID, 1, kPanelEdge);
    DrawPanel(dc, state->panel_brush, pen, 28, 124, 524, 476);
    DrawPanel(dc, state->panel_brush, pen, 542, 124, 1024, 476);
    DrawPanel(dc, state->panel_brush, pen, 28, 622, 1024, 738);
    DeleteObject(pen);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, kText);
    HGDIOBJ old_font = SelectObject(dc, state->title_font);
    TextOutW(dc, 34, 30, L"FlashCast Host", 14);
    SelectObject(dc, state->body_font);
    SetTextColor(dc, kMuted);
    RECT subtitle{36, 76, 500, 100};
    DrawTextW(dc, L"LIVE DESKTOP TRANSMITTER", -1, &subtitle, DT_LEFT | DT_SINGLELINE);
    SetTextColor(dc, state->streaming ? kAccent : kMuted);
    const wchar_t* mode = state->streaming ? L"STREAMING" : L"READY";
    TextOutW(dc, 1003, 40, mode, static_cast<int>(wcslen(mode)));
    HBRUSH dot = CreateSolidBrush(state->streaming ? kAccent : kAccentDark);
    HGDIOBJ old_brush = SelectObject(dc, dot);
    Ellipse(dc, 979, 42, 995, 58);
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
        config->target_width = 1280;
        config->target_height = 720;
    } else if (resolution_selection == 2) {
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
    state->previous_stats_tick = 0;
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
    if (state->previous_stats_tick != 0 && now > state->previous_stats_tick) {
        const uint64_t delta = bytes >= state->previous_bytes ? bytes - state->previous_bytes : 0;
        mbps = static_cast<double>(delta) * 8.0 /
               static_cast<double>(now - state->previous_stats_tick) / 1000.0;
    }
    state->previous_stats_tick = now;
    state->previous_bytes = bytes;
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
            SetTimer(window, kStatsTimer, 500, nullptr);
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
            if (item->CtlID == IDC_STREAM) {
                const COLORREF color = state->streaming ? kStop : kAccent;
                HBRUSH brush = CreateSolidBrush(color);
                HPEN pen = CreatePen(PS_SOLID, 1, color);
                HGDIOBJ old_brush = SelectObject(item->hDC, brush);
                HGDIOBJ old_pen = SelectObject(item->hDC, pen);
                RoundRect(item->hDC, item->rcItem.left, item->rcItem.top,
                          item->rcItem.right, item->rcItem.bottom, 8, 8);
                SetBkMode(item->hDC, TRANSPARENT);
                SetTextColor(item->hDC, RGB(13, 30, 29));
                SelectObject(item->hDC, state->title_font);
                const wchar_t* caption = state->streaming ? L"Stop stream" : L"Start stream";
                DrawTextW(item->hDC, caption, -1, const_cast<RECT*>(&item->rcItem),
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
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
        case WM_SIZE:
            if (wparam == SIZE_MINIMIZED) {
                AddTrayIcon(state);
                ShowWindow(window, SW_HIDE);
            } else {
                RemoveTrayIcon(state);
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

    constexpr DWORD window_style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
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
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
