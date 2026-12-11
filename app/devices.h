// SPDX-License-Identifier: Apache-2.0
// Windows audio device / session helpers (COM must be initialised by caller).
#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <string>
#include <vector>

namespace hp {

struct AppSession {
    std::string exe;        // QQMusic.exe
    std::string endpoint;   // friendly name of the render endpoint it plays to
    DWORD pid = 0;
    bool active = false;    // currently producing sound
};

struct Endpoint {
    std::string name;
    std::wstring id;
};

Microsoft::WRL::ComPtr<IMMDeviceEnumerator> deviceEnumerator();
std::string endpointName(IMMDevice* device);
std::vector<Endpoint> listEndpoints(EDataFlow flow);
// First active endpoint of `flow` whose name contains `keyword` (case-insensitive).
Microsoft::WRL::ComPtr<IMMDevice> findEndpoint(EDataFlow flow, const std::string& keyword);
std::string defaultRenderName();

// Every audio session of every active render endpoint, excluding ourselves.
std::vector<AppSession> listAppSessions();
std::string processExeName(DWORD pid);
bool isOwnProduct(const std::string& exe);   // HomePodTray*.exe, never captured

// Topmost running processes whose exe name is in `apps` (a child of a
// matching parent is covered by the parent's process-tree capture).
std::vector<DWORD> appProcessRoots(const std::vector<std::string>& apps);

// Process-loopback capture needs Windows 10 build 20348 / Windows 11.
bool processLoopbackSupported();

}  // namespace hp
