// SPDX-License-Identifier: Apache-2.0
// HomePodTray v0.2 — window, tray icon and settings UI.
#include "common.h"
#include "config.h"
#include "devices.h"
#include "discovery.h"
#include "engine.h"
#include "resources.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

using namespace hp;

namespace hp {
int runSelfTest(const std::filesystem::path& dataDir, const Config& config, bool openResult);
int runSessionTest(Config config, int seconds, bool cableSource);
}

namespace {

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_DISCOVERED = WM_APP + 2;
constexpr UINT WM_SHOW_EXISTING = WM_APP + 3;
constexpr wchar_t kClassName[] = L"HomePodTrayV2Window";
constexpr wchar_t kTitle[] = L"HomePod 投射";
constexpr wchar_t kRunValue[] = L"HomePodTray-v0.2";
constexpr int kBaseWidth = 720, kBaseHeight = 656;

enum Id : int {
    IdReceiver = 101, IdSearch, IdIp, IdSource, IdCable, IdApps, IdRefreshApps, IdMixer, IdOutput, IdLatency, IdVolume,
    IdReconnect, IdAutoConnect, IdAutostart, IdConnect, IdDisconnect, IdApply, IdLog, IdStatus,
    MenuShow = 1001, MenuConnect, MenuDisconnect, MenuLog, MenuQuit,
};

struct Placed { HWND hwnd; int x, y, w, h; bool bold; };

HINSTANCE instance;
HWND window;
HFONT font, boldFont;
UINT dpi = 96;
std::vector<Placed> placed;
HWND cReceiver, cSearch, cIp, cSource, cCable, cApps, cOutput, cLatency, cVolume, cVolumeLabel, cReconnect, cAutoConnect,
    cAutostart, cConnect, cDisconnect, cApply, cStatus;
UINT taskbarCreated;
HICON iconNormal, iconWarning;
bool trayAdded = false;

Config config;
std::unique_ptr<SettingsStore> store;
std::unique_ptr<Engine> engine;
std::filesystem::path dataDir;

std::mutex receiversMutex;
std::vector<Receiver> receivers;      // last discovery result
std::vector<Receiver> receiverRows;   // what the combo shows, row-aligned
std::atomic<bool> discovering{false};
std::atomic<bool> cancelDiscovery{false};
int discoveryRetries = 0;             // automatic re-searches after an empty result
std::thread discoveryThread;

std::vector<std::string> appRows;     // exe per list row
bool populatingApps = false;
bool saveVolumePending = false;
std::wstring lastStatusText;
EngineStatus::State lastTrayState = EngineStatus::State::Idle;
std::string lastTrayTip;

int px(int v) { return MulDiv(v, int(dpi), 96); }

std::wstring windowText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring text(size_t(n) + 1, L'\0');
    GetWindowTextW(h, text.data(), n + 1);
    text.resize(size_t(n));
    return text;
}

void save() { store->save(config); }

bool validIpv4(const std::string& ip) {
    IN_ADDR address{};
    return inet_pton(AF_INET, ip.c_str(), &address) == 1;
}

// ---------------------------------------------------------------- layout

HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0,
         bool bold = false, DWORD ex = 0) {
    HWND hwnd = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, window,
                                reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
    placed.push_back({hwnd, x, y, w, h, bold});
    return hwnd;
}

void makeFonts() {
    if (font) DeleteObject(font);
    if (boldFont) DeleteObject(boldFont);
    const auto make = [](int pt, int weight) {
        return CreateFontW(-MulDiv(pt, int(dpi), 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                           L"Microsoft YaHei UI");
    };
    font = make(9, FW_NORMAL);
    boldFont = make(13, FW_SEMIBOLD);
}

void layout() {
    for (const auto& p : placed) {
        MoveWindow(p.hwnd, px(p.x), px(p.y), px(p.w), px(p.h), FALSE);
        SendMessageW(p.hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(p.bold ? boldFont : font), FALSE);
    }
    ListView_SetColumnWidth(cApps, 0, px(190));
    ListView_SetColumnWidth(cApps, 1, px(330));
    ListView_SetColumnWidth(cApps, 2, px(130));
    InvalidateRect(window, nullptr, TRUE);
}

void createControls() {
    add(L"STATIC", L"HomePod 投射", SS_LEFT, 20, 12, 400, 30, 0, true);
    add(L"STATIC", wide(std::string("v") + kAppVersion).c_str(), SS_RIGHT, 560, 20, 140, 20);

    add(L"STATIC", L"HomePod", SS_LEFT, 20, 54, 88, 22);
    cReceiver = add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 110, 50, 450, 300, IdReceiver);
    cSearch = add(WC_BUTTONW, L"搜索 HomePod", BS_PUSHBUTTON | WS_TABSTOP, 570, 49, 130, 30, IdSearch);

    add(L"STATIC", L"IP 地址", SS_LEFT, 20, 90, 88, 22);
    cIp = add(WC_EDITW, L"", ES_AUTOHSCROLL | WS_TABSTOP, 110, 86, 180, 26, IdIp, false, WS_EX_CLIENTEDGE);
    add(L"STATIC", L"选择 HomePod 后自动填写；搜索不到时可手动输入", SS_LEFT, 300, 90, 400, 22);

    add(L"STATIC", L"音频来源", SS_LEFT, 20, 126, 88, 22);
    cSource = add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 110, 122, 330, 200, IdSource);
    add(L"STATIC", L"虚拟声卡", SS_LEFT, 460, 126, 70, 22);
    cCable = add(WC_EDITW, L"", ES_AUTOHSCROLL | WS_TABSTOP, 530, 122, 170, 26, IdCable, false, WS_EX_CLIENTEDGE);

    add(L"STATIC", L"投射哪些应用（打勾）", SS_LEFT, 20, 164, 300, 22);
    add(WC_BUTTONW, L"刷新列表", BS_PUSHBUTTON | WS_TABSTOP, 430, 158, 130, 28, IdRefreshApps);
    add(WC_BUTTONW, L"打开音量合成器", BS_PUSHBUTTON | WS_TABSTOP, 570, 158, 130, 28, IdMixer);
    cApps = add(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER | WS_TABSTOP, 20, 192, 680, 140,
                IdApps, false, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(cApps, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 100;
    for (const wchar_t* title : {L"应用", L"声音输出到", L"状态"}) {
        col.pszText = const_cast<wchar_t*>(title);
        ListView_InsertColumn(cApps, Header_GetItemCount(ListView_GetHeader(cApps)), &col);
    }
    add(L"STATIC",
        L"提示：在 Windows“音量合成器”里把勾选应用的输出设为 CABLE Input，电脑就不会同时出声，其它程序照常使用扬声器。",
        SS_LEFT, 20, 338, 680, 36);

    add(L"STATIC", L"播放到", SS_LEFT, 20, 386, 88, 22);
    cOutput = add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 110, 382, 240, 200, IdOutput);
    add(L"STATIC", L"延迟调节", SS_LEFT, 370, 386, 68, 22);
    cLatency = add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, 440, 382, 260, 220, IdLatency);

    add(L"STATIC", L"HomePod 音量", SS_LEFT, 20, 424, 88, 22);
    cVolume = add(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 104, 418, 530, 30, IdVolume);
    cVolumeLabel = add(L"STATIC", L"", SS_LEFT, 642, 424, 60, 22);

    cReconnect = add(WC_BUTTONW, L"断线自动重连", BS_AUTOCHECKBOX | WS_TABSTOP, 20, 458, 170, 24, IdReconnect);
    cAutoConnect = add(WC_BUTTONW, L"程序启动后自动连接", BS_AUTOCHECKBOX | WS_TABSTOP, 200, 458, 200, 24, IdAutoConnect);
    cAutostart = add(WC_BUTTONW, L"登录 Windows 后启动（托盘）", BS_AUTOCHECKBOX | WS_TABSTOP, 410, 458, 290, 24, IdAutostart);

    cConnect = add(WC_BUTTONW, L"连接", BS_DEFPUSHBUTTON | WS_TABSTOP, 20, 490, 110, 32, IdConnect);
    cDisconnect = add(WC_BUTTONW, L"断开", BS_PUSHBUTTON | WS_TABSTOP, 140, 490, 110, 32, IdDisconnect);
    cApply = add(WC_BUTTONW, L"应用设置并重连", BS_PUSHBUTTON | WS_TABSTOP, 260, 490, 160, 32, IdApply);
    add(WC_BUTTONW, L"打开日志", BS_PUSHBUTTON | WS_TABSTOP, 590, 490, 110, 32, IdLog);

    cStatus = add(WC_EDITW, L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, 20, 532, 680, 92, IdStatus,
                  false, WS_EX_CLIENTEDGE);
    add(L"STATIC", L"关闭窗口会缩到托盘继续运行；右键托盘图标可退出。", SS_LEFT, 20, 630, 680, 20);

    SendMessageW(cVolume, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    SendMessageW(cVolume, TBM_SETPAGESIZE, 0, 5);
    for (const wchar_t* s : {L"只投勾选的应用（推荐，需 Windows 11）", L"虚拟声卡录音端（CABLE Output 的全部声音）"})
        SendMessageW(cSource, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    for (const wchar_t* s : {L"仅 HomePod", L"HomePod + 电脑默认输出", L"仅电脑默认输出（测试用）"})
        SendMessageW(cOutput, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    for (const wchar_t* s : {
             L"标准（约 1.8 秒，最稳定）",
             L"较低（约 0.6 秒，更跟手）",
             L"低（约 0.35 秒，推荐）",
             L"很低（约 0.25 秒）",
             L"最低（约 0.2 秒，需网络好）",
         })
        SendMessageW(cLatency, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    makeFonts();
    layout();
}

// ---------------------------------------------------------------- receivers

void fillReceivers() {
    std::vector<Receiver> found;
    {
        std::lock_guard lock(receiversMutex);
        found = receivers;
    }
    receiverRows.clear();
    const bool known = std::any_of(found.begin(), found.end(), [](const Receiver& r) { return r.ip == config.receiverIp; });
    if (!config.receiverIp.empty() && !known) {
        Receiver last;
        last.ip = config.receiverIp;
        last.port = config.port;
        last.name = config.receiverName.empty() ? "上次使用的 HomePod" : config.receiverName;
        receiverRows.push_back(last);
    }
    receiverRows.insert(receiverRows.end(), found.begin(), found.end());
    SendMessageW(cReceiver, CB_RESETCONTENT, 0, 0);
    int selected = -1;
    for (size_t i = 0; i < receiverRows.size(); ++i) {
        const auto text = wide(receiverRows[i].label());
        SendMessageW(cReceiver, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
        if (receiverRows[i].ip == config.receiverIp) selected = int(i);
    }
    if (receiverRows.empty()) {
        SendMessageW(cReceiver, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(discovering ? L"正在搜索局域网中的 HomePod…" : L"没有找到 HomePod，可点“搜索”或手动填写 IP"));
        selected = 0;
    }
    SendMessageW(cReceiver, CB_SETCURSEL, WPARAM(selected), 0);
    SetWindowTextW(cSearch, discovering ? L"搜索中…" : L"搜索 HomePod");
    EnableWindow(cSearch, !discovering);
}

void startDiscovery() {
    if (discovering.exchange(true)) return;
    if (discoveryThread.joinable()) discoveryThread.join();
    cancelDiscovery = false;
    fillReceivers();
    discoveryThread = std::thread([] {
        std::vector<Receiver> found;
        try {
            found = discoverReceivers(&cancelDiscovery);
            if (!cancelDiscovery) {
                std::string names;
                for (const auto& r : found) names += " [" + r.name + " " + r.ip + ":" + std::to_string(r.port) + " " + r.model + "]";
                logLine("discovery: " + std::to_string(found.size()) + " receiver(s)" + names);
            }
        } catch (const std::exception& e) {
            if (!cancelDiscovery) logLine(std::string("discovery failed: ") + e.what());
        }
        if (cancelDiscovery) return;
        {
            std::lock_guard lock(receiversMutex);
            receivers = std::move(found);
        }
        PostMessageW(window, WM_DISCOVERED, 0, 0);
    });
}

// ---------------------------------------------------------------- apps list

void fillApps() {
    std::map<std::string, std::pair<std::set<std::string>, bool>> rows;   // lower(exe) -> endpoints, active
    std::map<std::string, std::string> display;
    for (const auto& app : config.apps) { rows[lower(app)]; display[lower(app)] = app; }
    try {
        for (const auto& s : listAppSessions()) {
            auto& row = rows[lower(s.exe)];
            row.first.insert(s.endpoint);
            row.second = row.second || s.active;
            if (!display.count(lower(s.exe))) display[lower(s.exe)] = s.exe;
        }
    } catch (const std::exception& e) {
        logLine(std::string("list apps: ") + e.what());
    }
    populatingApps = true;
    SendMessageW(cApps, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(cApps);
    appRows.clear();
    // Selected apps first, then the rest alphabetically.
    std::vector<std::string> keys;
    for (const auto& [key, row] : rows) keys.push_back(key);
    std::stable_sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) {
        return containsApp(config.apps, a) && !containsApp(config.apps, b);
    });
    for (const auto& key : keys) {
        const auto& row = rows[key];
        const int index = int(appRows.size());
        appRows.push_back(display[key]);
        auto exe = wide(display[key]);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = index;
        item.pszText = exe.data();
        ListView_InsertItem(cApps, &item);
        std::string endpoints;
        for (const auto& e : row.first) endpoints += (endpoints.empty() ? "" : "；") + e;
        auto ep = wide(endpoints.empty() ? "—" : endpoints);
        ListView_SetItemText(cApps, index, 1, ep.data());
        bool toCable = !row.first.empty() && std::all_of(row.first.begin(), row.first.end(),
                                                         [](const std::string& e) { return icontains(e, config.cable); });
        auto state = wide(row.first.empty() ? "未运行" : row.second ? (toCable ? "播放中 · 仅虚拟声卡" : "播放中") : "空闲");
        ListView_SetItemText(cApps, index, 2, state.data());
        ListView_SetCheckState(cApps, index, containsApp(config.apps, display[key]));
    }
    SendMessageW(cApps, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(cApps, nullptr, TRUE);
    populatingApps = false;
}

void appsChanged() {
    std::vector<std::string> selected;
    for (size_t i = 0; i < appRows.size(); ++i)
        if (ListView_GetCheckState(cApps, int(i))) selected.push_back(appRows[i]);
    if (selected == config.apps) return;
    config.apps = selected;
    save();
    engine->setApps(config.apps);   // live: no reconnect needed
    std::string list;
    for (const auto& a : selected) list += a + " ";
    logLine("apps selected: " + list);
}

// ---------------------------------------------------------------- settings <-> controls

void syncControls() {
    SetWindowTextW(cIp, wide(config.receiverIp).c_str());
    SetWindowTextW(cCable, wide(config.cable).c_str());
    SendMessageW(cSource, CB_SETCURSEL, WPARAM(int(config.source)), 0);
    SendMessageW(cOutput, CB_SETCURSEL, WPARAM(int(config.output)), 0);
    SendMessageW(cLatency, CB_SETCURSEL, WPARAM(int(config.latency)), 0);
    SendMessageW(cVolume, TBM_SETPOS, TRUE, config.volume);
    SetWindowTextW(cVolumeLabel, std::to_wstring(config.volume).c_str());
    Button_SetCheck(cReconnect, config.autoReconnect ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(cAutoConnect, config.autoConnect ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(cAutostart, config.autostart ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(cApps, config.source == Source::Apps);
    fillReceivers();
}

void readControls() {
    const std::string ip = trim(utf8(windowText(cIp)));
    if (ip != config.receiverIp) {
        config.receiverIp = ip;
        config.receiverName.clear();
        config.port = 7000;
        std::lock_guard lock(receiversMutex);
        for (const auto& r : receivers)
            if (r.ip == ip) { config.receiverName = r.name; config.port = r.port; }
    }
    const std::string cable = trim(utf8(windowText(cCable)));
    config.cable = cable.empty() ? "CABLE" : cable;
    config.source = Source(std::clamp(int(SendMessageW(cSource, CB_GETCURSEL, 0, 0)), 0, 1));
    config.output = Output(std::clamp(int(SendMessageW(cOutput, CB_GETCURSEL, 0, 0)), 0, 2));
    config.latency = LatencyMode(std::clamp(int(SendMessageW(cLatency, CB_GETCURSEL, 0, 0)), 0, kLatencyModeCount - 1));
    config.autoReconnect = Button_GetCheck(cReconnect) == BST_CHECKED;
    config.autoConnect = Button_GetCheck(cAutoConnect) == BST_CHECKED;
}

std::wstring autostartCommand() {
    wchar_t path[32768];
    const DWORD n = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
    if (n == 0 || n >= std::size(path)) return {};
    return L"\"" + std::wstring(path, n) + L"\" --tray";
}

bool queryAutostartEnabled() {
    const std::wstring expected = autostartCommand();
    if (expected.empty()) return false;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE,
                      &key) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, bytes = 0;
    bool matches = false;
    if (RegQueryValueExW(key, kRunValue, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t)) {
        std::wstring actual(bytes / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(key, kRunValue, nullptr, &type, reinterpret_cast<BYTE*>(actual.data()), &bytes) ==
            ERROR_SUCCESS) {
            while (!actual.empty() && actual.back() == L'\0') actual.pop_back();
            matches = iequals(utf8(actual), utf8(expected));
        }
    }
    RegCloseKey(key);
    return matches;
}

bool setAutostart(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    LONG result;
    if (enable) {
        const std::wstring command = autostartCommand();
        if (command.empty()) { RegCloseKey(key); return false; }
        result = RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                                DWORD((command.size() + 1) * sizeof(wchar_t)));
    } else {
        result = RegDeleteValueW(key, kRunValue);
        if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

void showWindow();

bool validateForConnect(HWND owner) {
    if (config.output != Output::LocalOnly && !validIpv4(config.receiverIp)) {
        if (owner && !IsWindowVisible(owner)) showWindow();
        MessageBoxW(owner, L"请先选择一个 HomePod，或在“IP 地址”里填写有效的 IPv4 地址（例如 192.168.1.20）。", kTitle,
                    MB_ICONWARNING);
        return false;
    }
    if (config.source == Source::Apps && config.apps.empty()) {
        if (owner && !IsWindowVisible(owner)) showWindow();
        MessageBoxW(owner, L"请在列表里勾选至少一个要投射的应用（例如 QQMusic.exe）。\n\n"
                           L"列表里没有？先让该应用播放一下声音，再点“刷新列表”。",
                    kTitle, MB_ICONINFORMATION);
        return false;
    }
    return true;
}

void connect(bool interactive) {
    readControls();
    save();
    if (!validateForConnect(interactive ? window : nullptr)) return;
    engine->start(config);
    lastStatusText.clear();
}

// ---------------------------------------------------------------- status + tray

std::wstring statusText(const EngineStatus& s, bool running) {
    std::string text = s.headline;
    if (!s.detail.empty()) text += "\r\n" + s.detail;
    for (const auto& w : s.warnings) text += "\r\n⚠ " + w;
    if (running && s.output != Output::LocalOnly &&
        (s.state == EngineStatus::State::Streaming || s.state == EngineStatus::State::Waiting)) {
        text += "\r\n缓冲 " + std::to_string(int(s.bufferMs + 0.5)) + " ms · 延迟 " +
                std::to_string(s.protocolLatencyMs) + " ms · 时钟补偿 " + fmt1(s.ppm) +
                " ppm · 欠载 " + std::to_string(s.underflows) + " · 重传请求 " + std::to_string(s.retransmits) +
                " · 自动重连 " + std::to_string(s.reconnects) + " 次";
        if (!s.format.empty()) text += " · 采集格式 " + s.format;
    }
    return wide(text);
}

void updateTray(bool add) {
    const auto s = engine->status();
    const bool bad = s.state == EngineStatus::State::Error || s.state == EngineStatus::State::Reconnecting;
    std::string tip = "HomePod 投射：" + s.headline;
    if (!add && trayAdded && tip == lastTrayTip && s.state == lastTrayState) return;
    lastTrayTip = tip;
    lastTrayState = s.state;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = window;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = bad ? iconWarning : iconNormal;
    wcsncpy_s(nid.szTip, wide(tip).c_str(), _TRUNCATE);
    if (add || !trayAdded) trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    else Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void refreshStatus() {
    const bool running = engine->running();
    const auto s = engine->status();
    const auto text = statusText(s, running);
    if (text != lastStatusText) {
        lastStatusText = text;
        SetWindowTextW(cStatus, text.c_str());
    }
    EnableWindow(cConnect, !running);
    EnableWindow(cDisconnect, running);
    EnableWindow(cApply, running);
    updateTray(false);
}

void showWindow() {
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
    fillApps();
}

void openLog() {
    const auto path = logPath();
    if (!path.empty()) ShellExecuteW(window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void quit() {
    readControls();
    save();
    cancelDiscovery = true;
    ShowWindow(window, SW_HIDE);
    engine->stop();
    DestroyWindow(window);
}

void trayMenu() {
    const bool running = engine->running();
    const auto s = engine->status();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wide(s.headline).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, MenuShow, L"打开主窗口");
    AppendMenuW(menu, MF_STRING | (running ? MF_GRAYED : 0), MenuConnect, L"连接");
    AppendMenuW(menu, MF_STRING | (running ? 0 : MF_GRAYED), MenuDisconnect, L"断开");
    AppendMenuW(menu, MF_STRING, MenuLog, L"打开日志");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, MenuQuit, L"退出");
    SetMenuDefaultItem(menu, MenuShow, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(window);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, window, nullptr);
    DestroyMenu(menu);
    PostMessageW(window, WM_NULL, 0, 0);
    switch (cmd) {
    case MenuShow: showWindow(); break;
    case MenuConnect: connect(true); break;
    case MenuDisconnect: engine->requestStop(); lastStatusText.clear(); break;
    case MenuLog: openLog(); break;
    case MenuQuit: quit(); break;
    default: break;
    }
}

void settingChanged() {
    readControls();
    save();
    EnableWindow(cApps, config.source == Source::Apps);
}

// ---------------------------------------------------------------- window procedure

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == taskbarCreated && taskbarCreated) { trayAdded = false; updateTray(true); return 0; }
    switch (msg) {
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, GetSysColor(COLOR_WINDOW));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_DPICHANGED: {
        dpi = HIWORD(wp);
        makeFonts();
        const auto* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_TIMER:
        if (wp == 2) {   // automatic re-search after an empty result
            KillTimer(hwnd, 2);
            discovering = false;
            startDiscovery();
            return 0;
        }
        refreshStatus();
        if (saveVolumePending) { saveVolumePending = false; save(); }
        return 0;
    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(lp) == cVolume) {
            config.volume = int(SendMessageW(cVolume, TBM_GETPOS, 0, 0));
            SetWindowTextW(cVolumeLabel, std::to_wstring(config.volume).c_str());
            engine->setVolume(config.volume);
            saveVolumePending = true;
        }
        return 0;
    case WM_NOTIFY: {
        const auto* hdr = reinterpret_cast<const NMHDR*>(lp);
        if (hdr->idFrom == IdApps && hdr->code == LVN_ITEMCHANGED && !populatingApps) {
            const auto* nm = reinterpret_cast<const NMLISTVIEW*>(lp);
            if ((nm->uChanged & LVIF_STATE) && ((nm->uNewState ^ nm->uOldState) & LVIS_STATEIMAGEMASK)) appsChanged();
        }
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp), code = HIWORD(wp);
        switch (id) {
        case IdReceiver:
            if (code == CBN_SELCHANGE) {
                const int row = int(SendMessageW(cReceiver, CB_GETCURSEL, 0, 0));
                if (row >= 0 && size_t(row) < receiverRows.size()) {
                    config.receiverIp = receiverRows[size_t(row)].ip;
                    config.receiverName = receiverRows[size_t(row)].name;
                    config.port = receiverRows[size_t(row)].port;
                    SetWindowTextW(cIp, wide(config.receiverIp).c_str());
                    save();
                }
            }
            break;
        case IdIp:
        case IdCable:
            if (code == EN_KILLFOCUS) settingChanged();
            break;
        case IdSource:
        case IdOutput:
            if (code == CBN_SELCHANGE) settingChanged();
            break;
        case IdLatency:
            if (code == CBN_SELCHANGE) {
                settingChanged();
                if (engine->running() && validateForConnect(hwnd)) engine->start(config);
            }
            break;
        case IdReconnect:
        case IdAutoConnect:
            if (code == BN_CLICKED) settingChanged();
            break;
        case IdAutostart:
            if (code == BN_CLICKED) {
                const bool want = Button_GetCheck(cAutostart) == BST_CHECKED;
                if (setAutostart(want)) {
                    config.autostart = want;
                    save();
                } else {
                    Button_SetCheck(cAutostart, want ? BST_UNCHECKED : BST_CHECKED);
                    MessageBoxW(hwnd, L"无法修改当前用户的开机启动项。", kTitle, MB_ICONERROR);
                }
            }
            break;
        case IdSearch: discoveryRetries = 0; startDiscovery(); break;
        case IdRefreshApps: fillApps(); break;
        case IdMixer: ShellExecuteW(hwnd, L"open", L"ms-settings:apps-volume", nullptr, nullptr, SW_SHOWNORMAL); break;
        case IdConnect: connect(true); break;
        case IdDisconnect: engine->requestStop(); lastStatusText.clear(); break;
        case IdApply:
            readControls();
            save();
            if (validateForConnect(hwnd)) engine->start(config);
            break;
        case IdLog: openLog(); break;
        case IDCANCEL: ShowWindow(hwnd, SW_HIDE); break;   // Esc hides to tray
        default: break;
        }
        return 0;
    }
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) showWindow();
        else if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) trayMenu();
        return 0;
    case WM_DISCOVERED: {
        discovering = false;
        if (discoveryThread.joinable()) discoveryThread.join();
        bool ipRelocated = false;
        {   // settings imported from v0.1.x only know the IP: adopt the name;
            // if the router gave a known HomePod a new DHCP IP, follow it by name.
            std::lock_guard lock(receiversMutex);
            bool ipFound = false;
            for (const auto& r : receivers) {
                if (r.ip == config.receiverIp) {
                    ipFound = true;
                    if (config.receiverName != r.name || config.port != r.port) {
                        config.receiverName = r.name;
                        config.port = r.port;
                        save();
                    }
                }
            }
            if (!ipFound && !config.receiverName.empty()) {
                const Receiver* uniqueMatch = nullptr;
                int matches = 0;
                for (const auto& r : receivers) {
                    if (r.name == config.receiverName) { uniqueMatch = &r; ++matches; }
                }
                if (matches == 1 && uniqueMatch) {
                    logLine("discovery: receiver '" + uniqueMatch->name + "' IP updated " + config.receiverIp +
                            " -> " + uniqueMatch->ip);
                    config.receiverIp = uniqueMatch->ip;
                    config.port = uniqueMatch->port;
                    save();
                    ipRelocated = true;
                }
            }
            // A HomePod sometimes misses a query burst; search again shortly.
            if (receivers.empty() && discoveryRetries < 2) {
                ++discoveryRetries;
                discovering = true;   // keeps the "searching" text until the retry runs
                SetTimer(hwnd, 2, 2000, nullptr);
            }
        }
        if (ipRelocated) {
            SetWindowTextW(cIp, wide(config.receiverIp).c_str());
            if (engine->running()) {
                const auto st = engine->status().state;
                if (st == EngineStatus::State::Connecting || st == EngineStatus::State::Reconnecting)
                    engine->start(config);
            }
        }
        fillReceivers();
        // First run: nothing configured yet and exactly one receiver -> preselect it.
        if (config.receiverIp.empty() && receiverRows.size() == 1) {
            config.receiverIp = receiverRows[0].ip;
            config.receiverName = receiverRows[0].name;
            config.port = receiverRows[0].port;
            SetWindowTextW(cIp, wide(config.receiverIp).c_str());
            save();
            fillReceivers();
        }
        return 0;
    }
    case WM_SHOW_EXISTING: showWindow(); return 0;
    case WM_CLOSE: ShowWindow(hwnd, SW_HIDE); return 0;
    case WM_ENDSESSION:
        if (wp) { cancelDiscovery = true; engine->stop(); readControls(); save(); }
        return 0;
    case WM_DESTROY: {
        KillTimer(hwnd, 1);
        KillTimer(hwnd, 2);
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0);
        return 0;
    }
    default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

std::filesystem::path localAppData() {
    PWSTR path = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR commandLine, int) {
    instance = hInstance;
    const std::wstring args = commandLine ? commandLine : L"";
    const bool startHidden = args.find(L"--tray") != std::wstring::npos;

    // Diagnostic modes have no UI and may run next to the tray instance.
    const bool diagnostic = args.find(L"--selftest") != std::wstring::npos ||
                            args.find(L"--session-test") != std::wstring::npos;
    HANDLE single = diagnostic ? nullptr : CreateMutexW(nullptr, FALSE, L"Local\\HomePodTray-v0.2-single-instance");
    if (!diagnostic && (!single || GetLastError() == ERROR_ALREADY_EXISTS)) {
        if (HWND existing = FindWindowW(kClassName, nullptr)) PostMessageW(existing, WM_SHOW_EXISTING, 0, 0);
        if (single) CloseHandle(single);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    dataDir = localAppData() / L"HomePodTray-v0.2";
    std::error_code ec;
    std::filesystem::create_directories(dataDir, ec);
    logOpen(dataDir / L"HomePodTray.log");
    logLine(std::string("HomePodTray v") + kAppVersion + " started" + (startHidden ? " (tray)" : ""));
    store = std::make_unique<SettingsStore>(dataDir);
    config = store->load();
    if (args.find(L"--selftest") != std::wstring::npos) {
        const int code = runSelfTest(dataDir, config, args.find(L"--quiet") == std::wstring::npos);
        WSACleanup();
        CoUninitialize();
        return code;
    }
    if (const auto at = args.find(L"--session-test"); at != std::wstring::npos) {
        int seconds = 60;
        try { seconds = std::max(1, std::stoi(args.substr(at + 14))); } catch (...) {}
        Config test = config;
        if (args.find(L"--alt-id") != std::wstring::npos) {   // a second "device", separate log
            test.deviceId = makeDeviceId();
            logOpen(dataDir / L"HomePodTray-alt.log");
        }
        const int code = runSessionTest(test, seconds, args.find(L"--cable") != std::wstring::npos);
        WSACleanup();
        CoUninitialize();
        return code;
    }
    engine = std::make_unique<Engine>();

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    iconNormal = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_HOMEPOD), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    iconWarning = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_HOMEPOD_WARNING), IMAGE_ICON,
                                                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_HOMEPOD));
    wc.hIconSm = iconNormal;
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    window = CreateWindowExW(WS_EX_CONTROLPARENT, kClassName, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT, 400, 300,
                             nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    dpi = GetDpiForWindow(window);
    RECT rect{0, 0, px(kBaseWidth), px(kBaseHeight)};
    AdjustWindowRectExForDpi(&rect, style, FALSE, WS_EX_CONTROLPARENT, dpi);
    SetWindowPos(window, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top, SWP_NOMOVE | SWP_NOZORDER);
    createControls();
    // Reflect the actual Windows Run registry value rather than a stale flag (e.g. after moving the exe).
    const bool realAutostart = queryAutostartEnabled();
    if (config.autostart != realAutostart) { config.autostart = realAutostart; save(); }
    syncControls();
    fillApps();
    refreshStatus();

    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    updateTray(true);
    SetTimer(window, 1, 500, nullptr);
    if (!startHidden) {
        ShowWindow(window, SW_SHOW);
        UpdateWindow(window);
    }
    startDiscovery();
    if (config.autoConnect && validIpv4(config.receiverIp) && (config.source != Source::Apps || !config.apps.empty())) {
        logLine("auto connect on start-up");
        engine->start(config);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(window, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    cancelDiscovery = true;
    engine.reset();
    if (discoveryThread.joinable()) discoveryThread.join();
    logLine("exit");
    if (font) DeleteObject(font);
    if (boldFont) DeleteObject(boldFont);
    if (iconNormal) DestroyIcon(iconNormal);
    if (iconWarning) DestroyIcon(iconWarning);
    WSACleanup();
    CoUninitialize();
    CloseHandle(single);
    return 0;
}
