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

// Set while Explorer's taskbar is temporarily exposed for the UIA query.
// FluidWin's periodic hide logic checks this flag to avoid racing the scan.
inline std::atomic<bool> scanning{false};

struct Icon {
    std::wstring name;
    std::wstring className;
    std::wstring automationId;
    RECT bounds{};
    bool offscreen = false;
    int controlType = 0;
};

struct Result {
    HRESULT coInit = E_FAIL;
    HRESULT create = E_FAIL;
    HRESULT condition = E_FAIL;
    HRESULT root = E_FAIL;
    HRESULT controlFind = E_FAIL;
    HRESULT rawWalker = E_FAIL;
    ULONG taskbars = 0;
    ULONG madeVisible = 0;
    ULONG controlNodes = 0;
    ULONG rawNodes = 0;
    ULONG candidates = 0;
    ULONG skippedHidden = 0;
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

inline bool isTrayIconClass(const std::wstring& className, const std::wstring& automationId) {
    return className.find(L"NotifyIconView") != std::wstring::npos ||
           automationId == L"NotifyItemIcon";
}

inline void addCandidate(Result& result, IUIAutomationElement* element) {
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

    if (isTrayIconClass(className, automationId)) {
        ++result.candidates;
        if (offscreen || rect.right <= rect.left || rect.bottom <= rect.top) {
            ++result.skippedHidden;
            return;
        }

        // Some XAML providers expose the legacy accessible name only through the
        // LegacyIAccessible pattern; try it when the normal Name property is empty.
        if (name.empty()) {
            IUIAutomationLegacyIAccessiblePattern* legacy = nullptr;
            if (SUCCEEDED(element->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
                    __uuidof(IUIAutomationLegacyIAccessiblePattern), (void**)&legacy)) && legacy) {
                BSTR oldName = nullptr;
                if (SUCCEEDED(legacy->get_CurrentName(&oldName)) && oldName) {
                    name = oldName;
                    SysFreeString(oldName);
                }
                legacy->Release();
            }
        }
        if (name.empty()) return;

        const bool duplicate = std::any_of(result.icons.begin(), result.icons.end(), [&](const Icon& old) {
            return old.name == name && old.automationId == automationId &&
                   old.bounds.left == rect.left && old.bounds.top == rect.top &&
                   old.bounds.right == rect.right && old.bounds.bottom == rect.bottom;
        });
        if (!duplicate) result.icons.push_back({name, className, automationId, rect, false, controlType});
    }
}

inline void scanControlTree(Result& result, IUIAutomationElement* root,
                            IUIAutomationCondition* trueCondition) {
    if (!root || !trueCondition) return;
    IUIAutomationElementArray* all = nullptr;
    result.controlFind = root->FindAll(TreeScope_Descendants, trueCondition, &all);
    if (FAILED(result.controlFind) || !all) return;

    int count = 0;
    const HRESULT hrLength = all->get_Length(&count);
    if (SUCCEEDED(hrLength)) {
        for (int i = 0; i < count && result.controlNodes < 8000; ++i) {
            IUIAutomationElement* element = nullptr;
            if (SUCCEEDED(all->GetElement(i, &element)) && element) {
                ++result.controlNodes;
                addCandidate(result, element);
                element->Release();
            }
        }
    }
    all->Release();
}

inline void scanRawTree(Result& result, IUIAutomationTreeWalker* walker,
                        IUIAutomationElement* parent, int depth) {
    if (!walker || !parent || depth > 32 || result.rawNodes >= 8000) return;

    IUIAutomationElement* child = nullptr;
    if (FAILED(walker->GetFirstChildElement(parent, &child)) || !child) return;
    while (child && result.rawNodes < 8000) {
        ++result.rawNodes;
        addCandidate(result, child);

        IUIAutomationElement* next = nullptr;
        walker->GetNextSiblingElement(child, &next);
        scanRawTree(result, walker, child, depth + 1);
        child->Release();
        child = next;
    }
    if (child) child->Release();
}

inline Result enumerateLiveIcons() {
    Result result;
    struct VisibilityRestore {
        std::vector<std::pair<HWND, bool>> windows;
        ~VisibilityRestore() {
            for (const auto& [hwnd, wasVisible] : windows) {
                if (IsWindow(hwnd) && !wasVisible && IsWindowVisible(hwnd))
                    ShowWindow(hwnd, SW_HIDE);
            }
            scanning.store(false, std::memory_order_release);
        }
    } restore;

    scanning.store(true, std::memory_order_release);

    // The main and secondary Explorer taskbars are deliberately hidden by FluidWin.
    // Reveal them without activation so Windows can materialize the XAML tray subtree.
    for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND previous = nullptr;
        while ((previous = FindWindowExW(nullptr, previous, cls, nullptr))) {
            const bool wasVisible = IsWindowVisible(previous) != FALSE;
            restore.windows.emplace_back(previous, wasVisible);
            ++result.taskbars;
            if (!wasVisible) ShowWindow(previous, SW_SHOWNOACTIVATE);
            if (IsWindowVisible(previous)) ++result.madeVisible;
        }
    }

    if (result.taskbars == 0) {
        result.diagnostic1 = L"Taskbars=0; Explorer taskbar window not found";
        result.diagnostic2 = L"No taskbar HWND to inspect";
        publishDiagnostic(result.diagnostic1, result.diagnostic2);
        return result;
    }

    // Allow Explorer to publish the taskbar's current XAML fragment after WM_SHOWWINDOW.
    Sleep(180);

    result.coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(result.coInit);
    if (FAILED(result.coInit) && result.coInit != RPC_E_CHANGED_MODE) {
        result.diagnostic1 = L"CoInitializeEx failed";
        result.diagnostic2 = L"UI Automation was not started";
        publishDiagnostic(result.diagnostic1, result.diagnostic2);
        return result;
    }

    IUIAutomation* automation = nullptr;
    result.create = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_IUIAutomation, (void**)&automation);
    if (SUCCEEDED(result.create) && automation) {
        IUIAutomationCondition* trueCondition = nullptr;
        result.condition = automation->CreateTrueCondition(&trueCondition);

        for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"NotifyIconOverflowWindow"}) {
            HWND previous = nullptr;
            while ((previous = FindWindowExW(nullptr, previous, cls, nullptr))) {
                IUIAutomationElement* root = nullptr;
                const HRESULT hrRoot = automation->ElementFromHandle(previous, &root);
                if (FAILED(hrRoot) || !root) {
                    result.root = hrRoot;
                    continue;
                }
                result.root = hrRoot;
                scanControlTree(result, root, trueCondition);

                IUIAutomationTreeWalker* raw = nullptr;
                result.rawWalker = automation->get_RawViewWalker(&raw);
                if (SUCCEEDED(result.rawWalker) && raw) {
                    scanRawTree(result, raw, root, 0);
                    raw->Release();
                }
                root->Release();
            }
        }

        if (trueCondition) trueCondition->Release();
        automation->Release();
    }

    if (uninitialize) CoUninitialize();

    wchar_t line1[256]{}, line2[256]{};
    swprintf(line1, 256, L"Taskbar=%lu/%lu UIA=%08lX Root=%08lX",
             (unsigned long)result.madeVisible, (unsigned long)result.taskbars,
             (unsigned long)result.create, (unsigned long)result.root);
    swprintf(line2, 256, L"Control=%lu Raw=%lu Tray=%lu Hidden=%lu",
             (unsigned long)result.controlNodes, (unsigned long)result.rawNodes,
             (unsigned long)result.candidates, (unsigned long)result.skippedHidden);
    result.diagnostic1 = line1;
    result.diagnostic2 = line2;

    if (result.icons.empty()) {
        // Show a few raw element names/classes so the next screenshot tells us what
        // Windows actually exposes on this build, not just whether FindAll returned.
        result.diagnostic2 += L" | no visible NotifyIconView nodes";
    } else {
        result.diagnostic2 += L" | ";
        for (size_t i = 0; i < result.icons.size() && i < 4; ++i) {
            if (i) result.diagnostic2 += L", ";
            result.diagnostic2 += result.icons[i].name.substr(0, 18);
        }
    }
    publishDiagnostic(result.diagnostic1, result.diagnostic2);
    return result;
}

} // namespace dock::trayproxy

#endif // FLUIDWIN_TRAY_PROXY_H
