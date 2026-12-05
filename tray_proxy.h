#pragma once
#ifndef FLUIDWIN_TRAY_PROXY_H
#define FLUIDWIN_TRAY_PROXY_H

#include <windows.h>
#include <UIAutomation.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace dock::trayproxy {

// Set while Explorer's taskbar/overflow UI is temporarily exposed.
// FluidWin can use this to avoid racing its own taskbar-hiding operations.
inline std::atomic<bool> scanning{false};

struct Icon {
    std::wstring name;
    std::wstring className;
    std::wstring automationId;
    RECT bounds{};
    bool overflow = false;
    int controlType = 0;
};

struct Result {
    HRESULT coInit = E_FAIL;
    HRESULT create = E_FAIL;
    HRESULT root = E_FAIL;
    HRESULT condition = E_FAIL;
    ULONG taskbars = 0;
    ULONG madeVisible = 0;
    ULONG userAreaButtons = 0;
    ULONG systemAreaButtons = 0;
    ULONG overflowAreaButtons = 0;
    ULONG iconsFound = 0;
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

inline void revealTaskbars(std::vector<std::pair<HWND, bool>>& windows, ULONG* found = nullptr,
                           ULONG* shown = nullptr) {
    for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND previous = nullptr;
        while ((previous = FindWindowExW(nullptr, previous, cls, nullptr))) {
            const bool wasVisible = IsWindowVisible(previous) != FALSE;
            windows.emplace_back(previous, wasVisible);
            if (found) ++*found;
            if (!wasVisible) ShowWindow(previous, SW_SHOWNOACTIVATE);
            if (IsWindowVisible(previous) && shown) ++*shown;
        }
    }
}

inline void restoreTaskbars(const std::vector<std::pair<HWND, bool>>& windows) {
    for (const auto& [hwnd, wasVisible] : windows) {
        if (IsWindow(hwnd) && !wasVisible && IsWindowVisible(hwnd))
            ShowWindow(hwnd, SW_HIDE);
    }
}

inline IUIAutomationElement* findNamed(IUIAutomation* automation, IUIAutomationElement* root,
                                       const wchar_t* name) {
    if (!automation || !root || !name) return nullptr;
    VARIANT value;
    VariantInit(&value);
    value.vt = VT_BSTR;
    value.bstrVal = SysAllocString(name);
    if (!value.bstrVal) return nullptr;

    IUIAutomationCondition* condition = nullptr;
    IUIAutomationElement* found = nullptr;
    const HRESULT created = automation->CreatePropertyCondition(UIA_NamePropertyId, value, &condition);
    VariantClear(&value);
    if (SUCCEEDED(created) && condition) {
        root->FindFirst(TreeScope_Descendants, condition, &found);
        condition->Release();
    }
    return found;
}

inline bool invokeElement(IUIAutomationElement* element) {
    if (!element) return false;
    IUIAutomationInvokePattern* invoke = nullptr;
    const HRESULT hr = element->GetCurrentPatternAs(
        UIA_InvokePatternId, IID_IUIAutomationInvokePattern, (void**)&invoke);
    if (FAILED(hr) || !invoke) return false;
    const HRESULT invoked = invoke->Invoke();
    invoke->Release();
    return SUCCEEDED(invoked);
}

inline void addButton(Result& result, IUIAutomationElement* element, bool overflow) {
    if (!element) return;

    BSTR bName = nullptr, bClass = nullptr, bId = nullptr;
    RECT rect{};
    BOOL offscreen = FALSE;
    int controlType = 0;
    element->get_CurrentName(&bName);
    element->get_CurrentClassName(&bClass);
    element->get_CurrentAutomationId(&bId);
    element->get_CurrentBoundingRectangle(&rect);
    element->get_CurrentIsOffscreen(&offscreen);
    element->get_CurrentControlType(&controlType);

    std::wstring name = bName ? bName : L"";
    const std::wstring className = bClass ? bClass : L"";
    const std::wstring automationId = bId ? bId : L"";
    if (bName) SysFreeString(bName);
    if (bClass) SysFreeString(bClass);
    if (bId) SysFreeString(bId);

    // Only live buttons in the real notification areas are accepted. Registry
    // history/process presence is deliberately not used as a source of icons:
    // those records can survive after an app removes its tray icon.
    if (controlType != UIA_ButtonControlTypeId || offscreen ||
        rect.right <= rect.left || rect.bottom <= rect.top || name.empty()) return;

    const bool duplicate = std::any_of(result.icons.begin(), result.icons.end(), [&](const Icon& old) {
        return old.name == name && old.automationId == automationId &&
               old.bounds.left == rect.left && old.bounds.top == rect.top &&
               old.bounds.right == rect.right && old.bounds.bottom == rect.bottom &&
               old.overflow == overflow;
    });
    if (!duplicate) result.icons.push_back({name, className, automationId, rect, overflow, controlType});
}

inline ULONG collectButtons(Result& result, IUIAutomationElement* area, bool overflow,
                            IUIAutomationCondition* buttonCondition) {
    if (!area || !buttonCondition) return 0;
    IUIAutomationElementArray* buttons = nullptr;
    if (FAILED(area->FindAll(TreeScope_Children, buttonCondition, &buttons)) || !buttons) return 0;

    int count = 0;
    ULONG collected = 0;
    if (SUCCEEDED(buttons->get_Length(&count))) {
        for (int i = 0; i < count && collected < 128; ++i) {
            IUIAutomationElement* button = nullptr;
            if (SUCCEEDED(buttons->GetElement(i, &button)) && button) {
                const size_t before = result.icons.size();
                addButton(result, button, overflow);
                if (result.icons.size() > before) ++collected;
                button->Release();
            }
        }
    }
    buttons->Release();
    return collected;
}

inline bool createAutomation(IUIAutomation** automation) {
    if (!automation) return false;
    *automation = nullptr;
    return SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUIAutomation, (void**)automation)) && *automation;
}

inline Result enumerateLiveIcons() {
    Result result;
    std::vector<std::pair<HWND, bool>> taskbars;
    scanning.store(true, std::memory_order_release);
    struct Cleanup {
        std::vector<std::pair<HWND, bool>>& windows;
        ~Cleanup() {
            restoreTaskbars(windows);
            scanning.store(false, std::memory_order_release);
        }
    } cleanup{taskbars};

    revealTaskbars(taskbars, &result.taskbars, &result.madeVisible);
    if (!result.taskbars) {
        result.diagnostic1 = L"Taskbars=0; Explorer taskbar window not found";
        result.diagnostic2 = L"No live notification-area UI is available";
        publishDiagnostic(result.diagnostic1, result.diagnostic2);
        return result;
    }

    // XAML taskbar elements are published only while Explorer's taskbar is visible.
    Sleep(120);
    result.coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(result.coInit);
    if (FAILED(result.coInit) && result.coInit != RPC_E_CHANGED_MODE) {
        result.diagnostic1 = L"CoInitializeEx failed";
        result.diagnostic2 = L"UI Automation could not be initialized";
        publishDiagnostic(result.diagnostic1, result.diagnostic2);
        return result;
    }

    IUIAutomation* automation = nullptr;
    if (createAutomation(&automation)) {
        IUIAutomationElement* desktop = nullptr;
        result.root = automation->GetRootElement(&desktop);
        if (SUCCEEDED(result.root) && desktop) {
            VARIANT typeValue;
            VariantInit(&typeValue);
            typeValue.vt = VT_I4;
            typeValue.lVal = UIA_ButtonControlTypeId;
            IUIAutomationCondition* buttonCondition = nullptr;
            result.condition = automation->CreatePropertyCondition(
                UIA_ControlTypePropertyId, typeValue, &buttonCondition);

            if (SUCCEEDED(result.condition) && buttonCondition) {
                // Current Windows exposes the taskbar's real notification icons
                // through these named UIA containers. Find them from the desktop
                // root because the XAML island is not reliably a child of the
                // Shell_TrayWnd window on Windows 11.
                IUIAutomationElement* userArea = findNamed(automation, desktop, L"User Promoted Notification Area");
                IUIAutomationElement* systemArea = findNamed(automation, desktop, L"System Promoted Notification Area");
                result.userAreaButtons = collectButtons(result, userArea, false, buttonCondition);
                result.systemAreaButtons = collectButtons(result, systemArea, false, buttonCondition);

                // Overflow icons do not exist in the UIA tree while the flyout is
                // collapsed. Expand the actual notification chevron, enumerate
                // the flyout's live buttons, and collapse it again afterwards.
                IUIAutomationElement* chevron = findNamed(automation, desktop, L"Notification Chevron");
                bool overflowOpened = chevron && invokeElement(chevron);
                if (overflowOpened) {
                    Sleep(140);
                    IUIAutomationElement* freshDesktop = nullptr;
                    if (SUCCEEDED(automation->GetRootElement(&freshDesktop)) && freshDesktop) {
                        IUIAutomationElement* overflowArea = findNamed(
                            automation, freshDesktop, L"Overflow Notification Area");
                        result.overflowAreaButtons = collectButtons(
                            result, overflowArea, true, buttonCondition);
                        if (overflowArea) overflowArea->Release();
                        freshDesktop->Release();
                    }
                    // Close only the flyout we opened. The UIA chevron itself may
                    // have been re-created when the taskbar XAML tree refreshed.
                    IUIAutomationElement* freshDesktop = nullptr;
                    if (SUCCEEDED(automation->GetRootElement(&freshDesktop)) && freshDesktop) {
                        IUIAutomationElement* freshChevron = findNamed(
                            automation, freshDesktop, L"Notification Chevron");
                        if (freshChevron) {
                            invokeElement(freshChevron);
                            freshChevron->Release();
                        }
                        freshDesktop->Release();
                    } else {
                        invokeElement(chevron);
                    }
                }

                buttonCondition->Release();
                if (userArea) userArea->Release();
                if (systemArea) systemArea->Release();
                if (chevron) chevron->Release();
            }
            desktop->Release();
        }
        automation->Release();
    }

    if (uninitialize) CoUninitialize();

    result.iconsFound = (ULONG)result.icons.size();
    wchar_t line1[256]{}, line2[256]{};
    swprintf(line1, 256, L"Live UIA: taskbars=%lu/%lu root=%08lX",
             (unsigned long)result.madeVisible, (unsigned long)result.taskbars,
             (unsigned long)result.root);
    swprintf(line2, 256, L"User=%lu System=%lu Overflow=%lu Total=%lu",
             (unsigned long)result.userAreaButtons, (unsigned long)result.systemAreaButtons,
             (unsigned long)result.overflowAreaButtons, (unsigned long)result.iconsFound);
    result.diagnostic1 = line1;
    result.diagnostic2 = line2;
    if (result.icons.empty()) result.diagnostic2 += L" | no live tray buttons exposed by UIA";
    publishDiagnostic(result.diagnostic1, result.diagnostic2);
    return result;
}

// Open the real Windows context menu for a live tray item. The menu belongs to
// the owning app, not to the tray button itself, so the right mouse event must
// be delivered at the icon's current screen coordinates.
inline bool rightClickIcon(const std::wstring& trayName, const std::wstring& automationId,
                           bool overflow) {
    if (trayName.empty()) return false;

    std::vector<std::pair<HWND, bool>> taskbars;
    scanning.store(true, std::memory_order_release);
    struct Cleanup {
        std::vector<std::pair<HWND, bool>>& windows;
        ~Cleanup() {
            restoreTaskbars(windows);
            scanning.store(false, std::memory_order_release);
        }
    } cleanup{taskbars};

    revealTaskbars(taskbars);
    if (taskbars.empty()) return false;
    Sleep(100);

    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(co);
    if (FAILED(co) && co != RPC_E_CHANGED_MODE) return false;

    bool clicked = false;
    IUIAutomation* automation = nullptr;
    if (createAutomation(&automation)) {
        IUIAutomationElement* desktop = nullptr;
        if (SUCCEEDED(automation->GetRootElement(&desktop)) && desktop) {
            if (overflow) {
                IUIAutomationElement* chevron = findNamed(automation, desktop, L"Notification Chevron");
                if (chevron) {
                    invokeElement(chevron);
                    chevron->Release();
                    Sleep(140);
                    desktop->Release();
                    desktop = nullptr;
                    automation->GetRootElement(&desktop);
                }
            }

            if (desktop) {
                IUIAutomationElement* area = findNamed(
                    automation, desktop, overflow ? L"Overflow Notification Area" : L"User Promoted Notification Area");
                if (!area && !overflow)
                    area = findNamed(automation, desktop, L"System Promoted Notification Area");

                if (area) {
                    VARIANT typeValue;
                    VariantInit(&typeValue);
                    typeValue.vt = VT_I4;
                    typeValue.lVal = UIA_ButtonControlTypeId;
                    IUIAutomationCondition* buttonCondition = nullptr;
                    if (SUCCEEDED(automation->CreatePropertyCondition(
                            UIA_ControlTypePropertyId, typeValue, &buttonCondition)) && buttonCondition) {
                        IUIAutomationElementArray* buttons = nullptr;
                        if (SUCCEEDED(area->FindAll(TreeScope_Children, buttonCondition, &buttons)) && buttons) {
                            int count = 0;
                            if (SUCCEEDED(buttons->get_Length(&count))) {
                                for (int i = 0; i < count && !clicked; ++i) {
                                    IUIAutomationElement* button = nullptr;
                                    if (FAILED(buttons->GetElement(i, &button)) || !button) continue;

                                    BSTR bName = nullptr, bId = nullptr;
                                    RECT rect{};
                                    BOOL offscreen = FALSE;
                                    button->get_CurrentName(&bName);
                                    button->get_CurrentAutomationId(&bId);
                                    button->get_CurrentBoundingRectangle(&rect);
                                    button->get_CurrentIsOffscreen(&offscreen);
                                    const std::wstring name = bName ? bName : L"";
                                    const std::wstring id = bId ? bId : L"";
                                    if (bName) SysFreeString(bName);
                                    if (bId) SysFreeString(bId);

                                    const bool idMatches = automationId.empty() || id == automationId;
                                    const bool nameMatches = _wcsicmp(name.c_str(), trayName.c_str()) == 0;
                                    if (!offscreen && nameMatches && idMatches &&
                                        rect.right > rect.left && rect.bottom > rect.top) {
                                        POINT pt{rect.left + (rect.right - rect.left) / 2,
                                                 rect.top + (rect.bottom - rect.top) / 2};
                                        if (SetCursorPos(pt.x, pt.y)) {
                                            INPUT input[2]{};
                                            input[0].type = INPUT_MOUSE;
                                            input[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
                                            input[1].type = INPUT_MOUSE;
                                            input[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
                                            clicked = SendInput(2, input, sizeof(INPUT)) == 2;
                                        }
                                    }
                                    button->Release();
                                }
                            }
                            buttons->Release();
                        }
                        buttonCondition->Release();
                    }
                    area->Release();
                }
                desktop->Release();
            }
        }
        automation->Release();
    }

    // Give Explorer time to deliver the click notification and let the owning
    // app create its popup before restoring the taskbar's previous visibility.
    if (clicked) Sleep(110);
    if (uninitialize) CoUninitialize();
    return clicked;
}

} // namespace dock::trayproxy

#endif // FLUIDWIN_TRAY_PROXY_H