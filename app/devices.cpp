// SPDX-License-Identifier: Apache-2.0
#include "devices.h"
#include "common.h"
#include "config.h"
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <tlhelp32.h>
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

using Microsoft::WRL::ComPtr;

namespace hp {

ComPtr<IMMDeviceEnumerator> deviceEnumerator() {
    ComPtr<IMMDeviceEnumerator> e;
    const HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e));
    if (FAILED(hr)) throw std::runtime_error("无法访问 Windows 音频设备（" + hresultText(hr) + "）");
    return e;
}

std::string endpointName(IMMDevice* device) {
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store))) return "未知设备";
    PROPVARIANT value;
    PropVariantInit(&value);
    std::string name = "未知设备";
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
        name = utf8(value.pwszVal);
    PropVariantClear(&value);
    return name;
}

std::vector<Endpoint> listEndpoints(EDataFlow flow) {
    std::vector<Endpoint> out;
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(deviceEnumerator()->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &devices))) return out;
    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (FAILED(devices->Item(i, &device))) continue;
        LPWSTR id = nullptr;
        Endpoint e;
        e.name = endpointName(device.Get());
        if (SUCCEEDED(device->GetId(&id))) { e.id = id; CoTaskMemFree(id); }
        out.push_back(std::move(e));
    }
    return out;
}

ComPtr<IMMDevice> findEndpoint(EDataFlow flow, const std::string& keyword) {
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(deviceEnumerator()->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &devices))) return {};
    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (SUCCEEDED(devices->Item(i, &device)) && icontains(endpointName(device.Get()), keyword)) return device;
    }
    return {};
}

std::string defaultRenderName() {
    ComPtr<IMMDevice> device;
    if (FAILED(deviceEnumerator()->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return {};
    return endpointName(device.Get());
}

bool isOwnProduct(const std::string& exe) {
    // Any build of this tool (other versions may run side by side): capturing
    // it would feed the cast back into itself.
    return lower(exe).rfind("homepodtray", 0) == 0;
}

namespace {

std::map<DWORD, std::string> snapshotProcessNames() {
    std::map<DWORD, std::string> out;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            out.emplace(entry.th32ProcessID, utf8(entry.szExeFile));
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return out;
}

bool processCreateTime(DWORD pid, uint64_t& out) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    FILETIME create{}, exitT{}, kernel{}, user{};
    const bool ok = GetProcessTimes(process, &create, &exitT, &kernel, &user) != FALSE;
    CloseHandle(process);
    if (!ok) return false;
    out = (uint64_t(create.dwHighDateTime) << 32) | create.dwLowDateTime;
    return true;
}

}  // namespace

std::string processExeName(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    std::wstring buffer(32768, L'\0');
    DWORD size = DWORD(buffer.size());
    std::string name;
    if (QueryFullProcessImageNameW(process, 0, buffer.data(), &size)) {
        buffer.resize(size);
        const auto slash = buffer.find_last_of(L"\\/");
        name = utf8(slash == std::wstring::npos ? buffer : buffer.substr(slash + 1));
    }
    CloseHandle(process);
    return name;
}

std::vector<AppSession> listAppSessions() {
    std::vector<AppSession> out;
    std::map<DWORD, std::string> names;
    std::map<DWORD, std::string> snapshotNames;
    bool snapshotLoaded = false;
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(deviceEnumerator()->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return out;
    UINT count = 0;
    devices->GetCount(&count);
    const DWORD self = GetCurrentProcessId();
    for (UINT d = 0; d < count; ++d) {
        ComPtr<IMMDevice> device;
        if (FAILED(devices->Item(d, &device))) continue;
        const std::string endpoint = endpointName(device.Get());
        ComPtr<IAudioSessionManager2> manager;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(manager.GetAddressOf()))))
            continue;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(manager->GetSessionEnumerator(&sessions))) continue;
        int total = 0;
        sessions->GetCount(&total);
        for (int i = 0; i < total; ++i) {
            ComPtr<IAudioSessionControl> session;
            if (FAILED(sessions->GetSession(i, &session))) continue;
            ComPtr<IAudioSessionControl2> detail;
            if (FAILED(session.As(&detail))) continue;
            DWORD pid = 0;
            if (FAILED(detail->GetProcessId(&pid)) || pid == 0 || pid == self) continue;
            AudioSessionState state = AudioSessionStateInactive;
            session->GetState(&state);
            if (state == AudioSessionStateExpired) continue;
            auto found = names.find(pid);
            if (found == names.end()) {
                std::string exe = processExeName(pid);
                // Elevated processes reject OpenProcess from a normal user; fall back to Toolhelp32.
                if (exe.empty()) {
                    if (!snapshotLoaded) { snapshotNames = snapshotProcessNames(); snapshotLoaded = true; }
                    if (const auto it = snapshotNames.find(pid); it != snapshotNames.end()) exe = it->second;
                }
                found = names.emplace(pid, std::move(exe)).first;
            }
            if (found->second.empty() || isOwnProduct(found->second)) continue;
            out.push_back({found->second, endpoint, pid, state == AudioSessionStateActive});
        }
    }
    std::sort(out.begin(), out.end(), [](const AppSession& a, const AppSession& b) { return lower(a.exe) < lower(b.exe); });
    return out;
}

std::vector<DWORD> appProcessRoots(const std::vector<std::string>& apps) {
    std::vector<DWORD> out;
    if (apps.empty()) return out;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::map<DWORD, DWORD> parent;
    std::set<DWORD> matches;
    const DWORD self = GetCurrentProcessId();
    if (Process32FirstW(snapshot, &entry)) {
        do {
            parent[entry.th32ProcessID] = entry.th32ParentProcessID;
            const std::string exe = utf8(entry.szExeFile);
            if (entry.th32ProcessID != self && !isOwnProduct(exe) && containsApp(apps, exe))
                matches.insert(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    std::map<DWORD, uint64_t> createTimes;
    auto getTime = [&](DWORD p, uint64_t& t) -> bool {
        auto it = createTimes.find(p);
        if (it == createTimes.end()) {
            uint64_t v = 0;
            it = createTimes.emplace(p, processCreateTime(p, v) ? v : 0ULL).first;
        }
        t = it->second;
        return t != 0;
    };
    for (DWORD pid : matches) {
        // Skip a process whose true ancestor is also selected: the ancestor's
        // process-tree capture already includes it. Verify creation times so a
        // recycled PID from a younger process is not mistaken for a parent.
        bool covered = false;
        std::set<DWORD> seen{pid};
        DWORD walk = pid;
        while (true) {
            const auto it = parent.find(walk);
            if (it == parent.end() || !seen.insert(it->second).second) break;
            const DWORD childPid = walk;
            const DWORD parentPid = it->second;
            uint64_t childT = 0, parentT = 0;
            if (getTime(childPid, childT) && getTime(parentPid, parentT) && parentT > childT) break;
            walk = parentPid;
            if (matches.count(walk)) { covered = true; break; }
        }
        if (!covered) out.push_back(pid);
    }
    return out;
}

bool processLoopbackSupported() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto fn = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (!fn || fn(&info) != 0) return true;
    return info.dwMajorVersion > 10 || (info.dwMajorVersion == 10 && info.dwBuildNumber >= 20348);
}

}  // namespace hp
