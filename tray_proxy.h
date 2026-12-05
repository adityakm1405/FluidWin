#pragma once
#ifndef FLUIDWIN_TRAY_PROXY_H
#define FLUIDWIN_TRAY_PROXY_H

#include <windows.h>
#include <shellapi.h>
#include <UIAutomation.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dock::trayproxy {

inline std::atomic<bool> scanning{false};

struct Icon {
    std::wstring name;
    std::wstring tooltip;
    std::wstring executable;
    std::wstring registryKey;
    GUID guid = GUID_NULL;
    UINT uid = 0;
    HWND owner = nullptr;
    RECT bounds{};
    bool hasGuid = false;
    bool hasUid = false;
    bool overflow = true;
    int overflowIndex = -1;
};

struct Result {
    ULONG registryEntries = 0;
    ULONG shellValidated = 0;
    ULONG rejectedStale = 0;
    ULONG guidEntries = 0;
    ULONG uidEntries = 0;
    std::vector<Icon> icons;
    std::wstring diagnostic1;
    std::wstring diagnostic2;
};

inline std::mutex diagnosticMutex;
inline std::wstring lastDiagnostic1, lastDiagnostic2;

inline std::wstring diagnosticLine1() {
    std::lock_guard<std::mutex> lock(diagnosticMutex);
    return lastDiagnostic1;
}
inline std::wstring diagnosticLine2() {
    std::lock_guard<std::mutex> lock(diagnosticMutex);
    return lastDiagnostic2;
}
inline void publishDiagnostic(const std::wstring& a, const std::wstring& b) {
    std::lock_guard<std::mutex> lock(diagnosticMutex);
    lastDiagnostic1 = a;
    lastDiagnostic2 = b;
}

inline bool readString(HKEY key, const wchar_t* valueName, std::wstring& out) {
    out.clear();
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) return false;
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2, L'\0');
    if (RegQueryValueExW(key, valueName, nullptr, &type, (LPBYTE)buffer.data(), &bytes) != ERROR_SUCCESS) return false;
    out.assign(buffer.data());
    if (type == REG_EXPAND_SZ && !out.empty()) {
        const DWORD needed = ExpandEnvironmentStringsW(out.c_str(), nullptr, 0);
        if (needed > 1 && needed < 32768) {
            std::vector<wchar_t> expanded(needed, L'\0');
            if (ExpandEnvironmentStringsW(out.c_str(), expanded.data(), needed)) out.assign(expanded.data());
        }
    }
    return !out.empty();
}

inline bool readNumber(HKEY key, const wchar_t* valueName, ULONGLONG& out) {
    out = 0;
    DWORD type = 0, bytes = sizeof(out);
    if (RegQueryValueExW(key, valueName, nullptr, &type, (LPBYTE)&out, &bytes) == ERROR_SUCCESS) {
        if (type == REG_QWORD && bytes >= sizeof(ULONGLONG)) return true;
        if (type == REG_DWORD && bytes >= sizeof(DWORD)) return true;
        if (type == REG_BINARY && (bytes == sizeof(DWORD) || bytes == sizeof(ULONGLONG))) return true;
    }
    out = 0;
    return false;
}

inline std::vector<std::wstring> orderedRegistryKeys(HKEY root) {
    std::vector<std::wstring> keys;
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(root, L"UIOrderList", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        type == REG_BINARY && bytes >= sizeof(ULONGLONG) && bytes <= 1024 * 1024) {
        std::vector<BYTE> data(bytes);
        if (RegQueryValueExW(root, L"UIOrderList", nullptr, &type, data.data(), &bytes) == ERROR_SUCCESS) {
            for (DWORD offset = 0; offset + sizeof(ULONGLONG) <= bytes; offset += sizeof(ULONGLONG)) {
                ULONGLONG id = 0;
                memcpy(&id, data.data() + offset, sizeof(id));
                if (id) keys.push_back(std::to_wstring(id));
            }
        }
    }

    // Older Windows builds may not have UIOrderList. Registry enumeration is
    // still safe here because every candidate must pass Shell_NotifyIconGetRect.
    if (keys.empty()) {
        for (DWORD i = 0;; ++i) {
            wchar_t keyName[256]{};
            DWORD length = (DWORD)std::size(keyName);
            if (RegEnumKeyExW(root, i, keyName, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            keys.emplace_back(keyName);
        }
    }
    return keys;
}

struct ProcessMap {
    std::unordered_map<DWORD, std::wstring> paths;
    std::unordered_map<DWORD, std::vector<HWND>> windows;
    std::function<std::wstring(const std::wstring&)> normalize;
};

inline void buildProcessMap(ProcessMap& map) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W process{};
    process.dwSize = sizeof(process);
    if (Process32FirstW(snapshot, &process)) do {
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.th32ProcessID);
        if (handle) {
            wchar_t path[32768]{};
            DWORD length = (DWORD)std::size(path);
            if (QueryFullProcessImageNameW(handle, 0, path, &length)) {
                map.paths[process.th32ProcessID] = map.normalize(path);
            }
            CloseHandle(handle);
        }
    } while (Process32NextW(snapshot, &process));
    CloseHandle(snapshot);
}

inline void addProcessWindow(ProcessMap& processes, HWND window) {
    if (!window || !IsWindow(window)) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid || processes.paths.find(pid) == processes.paths.end()) return;

    auto& windows = processes.windows[pid];
    if (std::find(windows.begin(), windows.end(), window) == windows.end())
        windows.push_back(window);
}

inline BOOL CALLBACK collectTopLevelProcessWindow(HWND window, LPARAM parameter) {
    addProcessWindow(*(ProcessMap*)parameter, window);
    return TRUE;
}

inline void buildProcessWindowMap(ProcessMap& processes) {
    // Ordinary top-level windows, including hidden/owner windows.
    EnumWindows(collectTopLevelProcessWindow, (LPARAM)&processes);

    // Message-only windows are not enumerated by EnumWindows. Notification
    // icon owners such as display-driver services and monitoring utilities
    // commonly register their callbacks on HWND_MESSAGE windows instead.
    HWND previous = nullptr;
    while ((previous = FindWindowExW(HWND_MESSAGE, previous, nullptr, nullptr)))
        addProcessWindow(processes, previous);
}

inline std::vector<HWND> windowsForExecutable(const ProcessMap& processes,
                                               const std::wstring& executable) {
    std::vector<HWND> result;
    for (const auto& [pid, path] : processes.paths) {
        if (path != executable) continue;
        auto found = processes.windows.find(pid);
        if (found == processes.windows.end()) continue;
        for (HWND window : found->second) {
            if (IsWindow(window) && std::find(result.begin(), result.end(), window) == result.end())
                result.push_back(window);
        }
    }
    return result;
}

inline bool liveRectForGuid(const GUID& guid, RECT& bounds) {
    NOTIFYICONIDENTIFIER id{};
    id.cbSize = sizeof(id);
    id.guidItem = guid;
    return SUCCEEDED(Shell_NotifyIconGetRect(&id, &bounds)) &&
           bounds.right > bounds.left && bounds.bottom > bounds.top;
}

inline bool liveRectForUid(const std::vector<HWND>& windows, UINT uid, HWND& owner, RECT& bounds) {
    for (HWND window : windows) {
        NOTIFYICONIDENTIFIER id{};
        id.cbSize = sizeof(id);
        id.hWnd = window;
        id.uID = uid;
        id.guidItem = GUID_NULL;
        if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &bounds)) &&
            bounds.right > bounds.left && bounds.bottom > bounds.top) {
            owner = window;
            return true;
        }
    }
    return false;
}

inline Result enumerateLiveIcons(const std::function<std::wstring(const std::wstring&)>& normalizePath) {
    Result result;
    scanning.store(true, std::memory_order_release);
    struct Reset { ~Reset() { scanning.store(false, std::memory_order_release); } } reset;

    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &root) != ERROR_SUCCESS) {
        result.diagnostic1 = L"NotifyIconSettings registry key unavailable";
        result.diagnostic2 = L"No notification icons can be verified";
        publishDiagnostic(result.diagnostic1, result.diagnostic2);
        return result;
    }

    ProcessMap processes;
    processes.normalize = normalizePath;
    buildProcessMap(processes);
    buildProcessWindowMap(processes);

    const std::vector<std::wstring> order = orderedRegistryKeys(root);
    int overflowIndex = 0;
    for (const std::wstring& keyName : order) {
        ++result.registryEntries;
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, keyName.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) continue;

        Icon icon;
        icon.registryKey = keyName;
        readString(key, L"ExecutablePath", icon.executable);
        readString(key, L"InitialTooltip", icon.tooltip);

        ULONGLONG number = 0;
        icon.hasUid = readNumber(key, L"UID", number);
        icon.uid = icon.hasUid ? (UINT)number : 0;

        ULONGLONG promoted = 0;
        if (readNumber(key, L"IsPromoted", promoted)) icon.overflow = (promoted == 0);

        std::wstring guidText;
        if (readString(key, L"IconGuid", guidText) &&
            SUCCEEDED(CLSIDFromString(guidText.c_str(), &icon.guid)) &&
            !IsEqualGUID(icon.guid, GUID_NULL)) {
            icon.hasGuid = true;
            ++result.guidEntries;
        }
        RegCloseKey(key);

        // Explorer's live icon table is the source of truth. Registry entries
        // can remain for days after an app removes its icon, so never display a
        // candidate unless Shell_NotifyIconGetRect confirms it still exists.
        bool active = false;
        if (icon.hasGuid)
            active = liveRectForGuid(icon.guid, icon.bounds);

        // Some applications register both an IconGuid and a legacy UID. If
        // the GUID is absent/stale, also try the (hWnd, uID) identity.
        if (!active && icon.hasUid && !icon.executable.empty()) {
            ++result.uidEntries;
            const std::vector<HWND> windows = windowsForExecutable(
                processes, normalizePath(icon.executable));
            active = liveRectForUid(windows, icon.uid, icon.owner, icon.bounds);
        }

        if (active) {
            ++result.shellValidated;
            if (icon.overflow) icon.overflowIndex = overflowIndex++;
            icon.name = icon.tooltip;
            if (icon.name.empty()) {
                const size_t slash = icon.executable.find_last_of(L"\\/");
                icon.name = slash == std::wstring::npos ? icon.executable : icon.executable.substr(slash + 1);
            }
            if (icon.name.empty()) icon.name = keyName;
            result.icons.push_back(std::move(icon));
        } else {
            ++result.rejectedStale;
        }
    }
    RegCloseKey(root);

    wchar_t line1[256]{}, line2[256]{};
    swprintf(line1, 256, L"Registry=%lu ShellLive=%lu Stale=%lu",
             (unsigned long)result.registryEntries, (unsigned long)result.shellValidated,
             (unsigned long)result.rejectedStale);
    swprintf(line2, 256, L"GUID=%lu UID=%lu Overflow=%d",
             (unsigned long)result.guidEntries, (unsigned long)result.uidEntries,
             overflowIndex);
    result.diagnostic1 = line1;
    result.diagnostic2 = line2;
    publishDiagnostic(result.diagnostic1, result.diagnostic2);
    return result;
}

inline bool sendRightClick(const RECT& bounds) {
    POINT point{bounds.left + (bounds.right - bounds.left) / 2,
                bounds.top + (bounds.bottom - bounds.top) / 2};
    if (!SetCursorPos(point.x, point.y)) return false;
    INPUT input[2]{};
    input[0].type = INPUT_MOUSE;
    input[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
    input[1].type = INPUT_MOUSE;
    input[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
    return SendInput(2, input, sizeof(INPUT)) == 2;
}

inline void revealTaskbars(std::vector<std::pair<HWND, bool>>& windows) {
    for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND previous = nullptr;
        while ((previous = FindWindowExW(nullptr, previous, cls, nullptr))) {
            const bool visible = IsWindowVisible(previous) != FALSE;
            windows.emplace_back(previous, visible);
            if (!visible) ShowWindow(previous, SW_SHOWNOACTIVATE);
        }
    }
}

inline void restoreTaskbars(const std::vector<std::pair<HWND, bool>>& windows) {
    for (const auto& [hwnd, wasVisible] : windows) {
        if (IsWindow(hwnd) && !wasVisible && IsWindowVisible(hwnd))
            ShowWindow(hwnd, SW_HIDE);
    }
}

inline void sendWinBEnter() {
    INPUT keys[4]{};
    keys[0].type = INPUT_KEYBOARD; keys[0].ki.wVk = VK_LWIN;
    keys[1].type = INPUT_KEYBOARD; keys[1].ki.wVk = 'B';
    keys[2].type = INPUT_KEYBOARD; keys[2].ki.wVk = 'B'; keys[2].ki.dwFlags = KEYEVENTF_KEYUP;
    keys[3].type = INPUT_KEYBOARD; keys[3].ki.wVk = VK_LWIN; keys[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, keys, sizeof(INPUT));
    Sleep(80);
    INPUT enter[2]{};
    enter[0].type = INPUT_KEYBOARD; enter[0].ki.wVk = VK_RETURN;
    enter[1].type = INPUT_KEYBOARD; enter[1].ki.wVk = VK_RETURN; enter[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, enter, sizeof(INPUT));
}

inline bool showOverflowContextMenu(const Icon& icon) {
    HWND outer = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
    if (!outer) {
        sendWinBEnter();
        Sleep(140);
        outer = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
    }
    if (!outer) return false;

    ShowWindowAsync(outer, SW_SHOW);
    Sleep(100);
    HWND inner = FindWindowExW(outer, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr);
    if (!inner) return false;

    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(co);
    if (FAILED(co) && co != RPC_E_CHANGED_MODE) return false;

    bool shown = false;
    IUIAutomation* automation = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IUIAutomation, (void**)&automation)) && automation) {
        IUIAutomationElement* root = nullptr;
        if (SUCCEEDED(automation->ElementFromHandle(inner, &root)) && root) {
            IUIAutomationCondition* allCondition = nullptr;
            if (SUCCEEDED(automation->CreateTrueCondition(&allCondition)) && allCondition) {
                IUIAutomationElementArray* children = nullptr;
                if (SUCCEEDED(root->FindAll(TreeScope_Children, allCondition, &children)) && children) {
                    int count = 0;
                    if (SUCCEEDED(children->get_Length(&count))) {
                        int selected = -1;
                        for (int i = 0; i < count; ++i) {
                            IUIAutomationElement* child = nullptr;
                            if (FAILED(children->GetElement(i, &child)) || !child) continue;
                            BSTR bName = nullptr;
                            child->get_CurrentName(&bName);
                            const std::wstring name = bName ? bName : L"";
                            if (bName) SysFreeString(bName);
                            if (!icon.tooltip.empty() && _wcsicmp(name.c_str(), icon.tooltip.c_str()) == 0) {
                                selected = i;
                                child->Release();
                                break;
                            }
                            child->Release();
                        }
                        if (selected < 0 && icon.overflowIndex >= 0 && icon.overflowIndex < count)
                            selected = icon.overflowIndex;

                        if (selected >= 0) {
                            IUIAutomationElement* element = nullptr;
                            if (SUCCEEDED(children->GetElement(selected, &element)) && element) {
                                IUIAutomationElement3* element3 = nullptr;
                                if (SUCCEEDED(element->QueryInterface(IID_PPV_ARGS(&element3))) && element3) {
                                    shown = SUCCEEDED(element3->ShowContextMenu());
                                    element3->Release();
                                }
                                element->Release();
                            }
                        }
                    }
                    children->Release();
                }
                allCondition->Release();
            }
            root->Release();
        }
        automation->Release();
    }
    if (uninitialize) CoUninitialize();
    Sleep(shown ? 120 : 0);
    ShowWindowAsync(outer, SW_HIDE);
    return shown;
}

inline HWND contextMenuWindow(HWND previousForeground) {
    HWND menu = FindWindowW(L"#32768", nullptr); // standard Win32 popup-menu window
    if (menu && IsWindowVisible(menu)) return menu;

    HWND foreground = GetForegroundWindow();
    if (foreground && foreground != previousForeground && IsWindowVisible(foreground)) {
        const LONG_PTR style = GetWindowLongPtrW(foreground, GWL_STYLE);
        if (style & WS_POPUP) return foreground;

        HWND popup = GetLastActivePopup(foreground);
        if (popup && popup != foreground && IsWindowVisible(popup) &&
            (GetWindowLongPtrW(popup, GWL_STYLE) & WS_POPUP))
            return popup;
    }
    return nullptr;
}

inline HWND taskbarForIcon(const std::vector<std::pair<HWND, bool>>& taskbars,
                              const RECT& iconBounds) {
    const POINT center{
        iconBounds.left + (iconBounds.right - iconBounds.left) / 2,
        iconBounds.top + (iconBounds.bottom - iconBounds.top) / 2
    };

    for (const auto& [window, wasVisible] : taskbars) {
        (void)wasVisible;
        RECT bounds{};
        if (IsWindow(window) && IsWindowVisible(window) &&
            GetWindowRect(window, &bounds) && PtInRect(&bounds, center))
            return window;
    }

    for (const auto& [window, wasVisible] : taskbars) {
        (void)wasVisible;
        if (IsWindow(window) && IsWindowVisible(window)) return window;
    }
    return nullptr;
}

// Keep the Control Center rendered while the hidden taskbar receives the real
// mouse input. The Shell taskbar is placed above the panel in the Z-order for
// the duration of the click; hiding the panel here caused the tray row to blink.
inline void placePanelBehindTaskbar(HWND panel, HWND glass, HWND taskbar) {
    if (!taskbar || !IsWindow(taskbar)) return;
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;

    // Notification-area taskbars are normally topmost. Reassert that state so
    // inserting the still-visible Control Center behind one does not demote it.
    SetWindowPos(taskbar, HWND_TOPMOST, 0, 0, 0, 0, flags);
    if (panel && IsWindowVisible(panel))
        SetWindowPos(panel, taskbar, 0, 0, 0, 0, flags);
    if (glass && IsWindowVisible(glass))
        SetWindowPos(glass, panel && IsWindowVisible(panel) ? panel : taskbar,
                     0, 0, 0, 0, flags);
}

inline void restorePanelAfterTrayClick(HWND panel, HWND glass, HWND previousForeground) {
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    HWND popup = contextMenuWindow(previousForeground);

    if (popup) {
        // Keep the native application's popup above the Control Center.
        if (glass && IsWindowVisible(glass))
            SetWindowPos(glass, popup, 0, 0, 0, 0, flags);
        if (panel && IsWindowVisible(panel))
            SetWindowPos(panel, popup, 0, 0, 0, 0, flags);
    } else {
        if (panel && IsWindowVisible(panel))
            SetWindowPos(panel, HWND_TOPMOST, 0, 0, 0, 0, flags);
        if (glass && IsWindowVisible(glass))
            SetWindowPos(glass, panel && IsWindowVisible(panel) ? panel : HWND_TOPMOST,
                         0, 0, 0, 0, flags);
    }
}

inline bool rightClickIcon(const Icon& icon, HWND panel = nullptr, HWND glass = nullptr) {
    std::vector<std::pair<HWND, bool>> taskbars;
    revealTaskbars(taskbars);

    const HWND previousForeground = GetForegroundWindow();
    RECT targetBounds = icon.bounds;
    const HWND taskbar = taskbarForIcon(taskbars, targetBounds);
    placePanelBehindTaskbar(panel, glass, taskbar);

    struct Cleanup {
        std::vector<std::pair<HWND, bool>>& windows;
        HWND panel;
        HWND glass;
        HWND previousForeground;
        ~Cleanup() {
            // Restore the panel's normal topmost placement before hiding the
            // temporary taskbar, so its content never disappears/reappears.
            restorePanelAfterTrayClick(panel, glass, previousForeground);
            restoreTaskbars(windows);
        }
    } cleanup{taskbars, panel, glass, previousForeground};

    bool opened = false;
    if (icon.overflow)
        opened = showOverflowContextMenu(icon);

    if (!opened) {
        bool active = false;
        if (icon.hasGuid) active = liveRectForGuid(icon.guid, targetBounds);
        else if (icon.hasUid && icon.owner) {
            HWND owner = nullptr;
            active = liveRectForUid({icon.owner}, icon.uid, owner, targetBounds);
        }
        if (!active) targetBounds = icon.bounds;
        opened = sendRightClick(targetBounds);
    }

    return opened;
}

} // namespace dock::trayproxy

#endif // FLUIDWIN_TRAY_PROXY_H