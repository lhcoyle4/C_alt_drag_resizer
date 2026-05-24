#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <tchar.h>
#include <atomic>
#include <string>
#include <mutex>

// Hotkey and Tray Icon IDs
#define ID_HOTKEY_CLOSE 1
#define IDI_TRAY_ICON   101
#define WM_TRAYICON     (WM_USER + 1)

// Menu Command IDs
#define IDM_HEADER      201
#define IDM_ENABLED     202
#define IDM_STARTUP     203
#define IDM_ABOUT       204
#define IDM_EXIT        205

// Global States
std::atomic<bool> g_Enabled(true);
HHOOK g_hMouseHook = NULL;
HWND g_hHelperWnd = NULL;
HICON g_hTrayIcon = NULL;
NOTIFYICONDATAA g_NID = { 0 };
HANDLE g_hHookThread = NULL;
DWORD g_HookThreadId = 0;

// Window Move/Resize Worker Thread State
struct WindowMoveData {
    HWND hwnd = NULL;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool requested = false;
};

WindowMoveData g_MoveData;
std::mutex g_MoveMutex;
std::atomic<bool> g_MoveThreadShutdown(false);
HANDLE g_hMoveEvent = NULL;
HANDLE g_hMoveThread = NULL;

// Mouse Drag/Resize State (Accessed on Hook Thread)
HWND g_TargetHwnd = NULL;
bool g_Dragging = false;
bool g_Resizing = false;
POINT g_StartMousePos = { 0, 0 };
RECT g_StartWindowRect = { 0, 0, 0, 0 };
bool g_ResizeEdges[4] = { false, false, false, false }; // Left, Top, Right, Bottom

// Forward Declarations
LRESULT CALLBACK HelperWndProc(HWND, UINT, WPARAM, LPARAM);
DWORD WINAPI HookThreadProc(LPVOID);
DWORD WINAPI WindowMoveThreadProc(LPVOID);
HICON CreateDynamicIcon(bool enabled);
void UpdateTrayIconTip();
void ShowInstructionsBox(HWND hWnd);
bool IsRunAtStartupEnabled();
void SetRunAtStartup(bool enable);
bool HasStartupFlag();

// Helper to check if a window is valid for dragging/resizing
bool IsValidWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (!IsWindowVisible(hwnd)) return false;
    if (IsIconic(hwnd)) return false; // Skip minimized windows

    char className[256];
    if (GetClassNameA(hwnd, className, sizeof(className))) {
        if (strcmp(className, "Shell_TrayWnd") == 0 || 
            strcmp(className, "WorkerW") == 0 || 
            strcmp(className, "Progman") == 0 ||
            strcmp(className, "Shell_SecondaryTrayWnd") == 0) {
            return false;
        }
    }
    
    if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) {
        return false;
    }
    
    return true;
}

// Get top level window under the mouse cursor
HWND GetTopLevelWindowUnderCursor() {
    POINT pt;
    if (GetCursorPos(&pt)) {
        HWND hwnd = WindowFromPoint(pt);
        if (hwnd) {
            HWND root = GetAncestor(hwnd, GA_ROOT);
            if (root) {
                return root;
            }
        }
    }
    return NULL;
}

// Low-Level Mouse Hook Callback
LRESULT CALLBACK MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode >= 0) {
        MSLLHOOKSTRUCT* pMouse = (MSLLHOOKSTRUCT*)lParam;
        
        // Escape cancels dragging/resizing and restores original state
        if ((g_Dragging || g_Resizing) && (GetAsyncKeyState(VK_ESCAPE) & 0x8000)) {
            if (g_TargetHwnd && IsWindow(g_TargetHwnd)) {
                {
                    std::lock_guard<std::mutex> lock(g_MoveMutex);
                    g_MoveData.hwnd = g_TargetHwnd;
                    g_MoveData.x = g_StartWindowRect.left;
                    g_MoveData.y = g_StartWindowRect.top;
                    g_MoveData.w = g_StartWindowRect.right - g_StartWindowRect.left;
                    g_MoveData.h = g_StartWindowRect.bottom - g_StartWindowRect.top;
                    g_MoveData.requested = true;
                }
                SetEvent(g_hMoveEvent);
            }
            g_Dragging = false;
            g_Resizing = false;
            g_TargetHwnd = NULL;
            return 1; // Swallowed
        }

        if (wParam == WM_LBUTTONDOWN) {
            if (g_Enabled && (GetAsyncKeyState(VK_MENU) & 0x8000)) {
                HWND hwnd = GetTopLevelWindowUnderCursor();
                if (IsValidWindow(hwnd)) {
                    g_TargetHwnd = hwnd;
                    g_Dragging = true;
                    g_Resizing = false;
                    g_StartMousePos = pMouse->pt;
                    
                    if (IsZoomed(g_TargetHwnd)) {
                        ShowWindow(g_TargetHwnd, SW_RESTORE);
                        // Brief async timeout wait to process restore and avoid freezing
                        SendMessageTimeoutA(g_TargetHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 50, NULL);
                    }
                    GetWindowRect(g_TargetHwnd, &g_StartWindowRect);
                    SetForegroundWindow(g_TargetHwnd);
                    SendMessageTimeoutA(g_TargetHwnd, WM_CANCELMODE, 0, 0, SMTO_ABORTIFHUNG, 50, NULL);
                    return 1; // Swallowed
                }
            }
        }
        else if (wParam == WM_LBUTTONUP) {
            if (g_Dragging) {
                g_Dragging = false;
                g_TargetHwnd = NULL;
                return 1; // Swallowed
            }
        }
        else if (wParam == WM_RBUTTONDOWN) {
            if (g_Enabled && (GetAsyncKeyState(VK_MENU) & 0x8000)) {
                HWND hwnd = GetTopLevelWindowUnderCursor();
                if (IsValidWindow(hwnd)) {
                    g_TargetHwnd = hwnd;
                    g_Dragging = false;
                    g_Resizing = true;
                    g_StartMousePos = pMouse->pt;
                    
                    if (IsZoomed(g_TargetHwnd)) {
                        ShowWindow(g_TargetHwnd, SW_RESTORE);
                        SendMessageTimeoutA(g_TargetHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 50, NULL);
                    }
                    GetWindowRect(g_TargetHwnd, &g_StartWindowRect);
                    
                    int w = g_StartWindowRect.right - g_StartWindowRect.left;
                    int h = g_StartWindowRect.bottom - g_StartWindowRect.top;
                    int rel_x = pMouse->pt.x - g_StartWindowRect.left;
                    int rel_y = pMouse->pt.y - g_StartWindowRect.top;
                    
                    g_ResizeEdges[0] = (rel_x < w / 2);     // Left
                    g_ResizeEdges[1] = (rel_y < h / 2);     // Top
                    g_ResizeEdges[2] = !g_ResizeEdges[0];    // Right
                    g_ResizeEdges[3] = !g_ResizeEdges[1];    // Bottom
                    
                    SetForegroundWindow(g_TargetHwnd);
                    SendMessageTimeoutA(g_TargetHwnd, WM_CANCELMODE, 0, 0, SMTO_ABORTIFHUNG, 50, NULL);
                    return 1; // Swallowed
                }
            }
        }
        else if (wParam == WM_RBUTTONUP) {
            if (g_Resizing) {
                g_Resizing = false;
                g_TargetHwnd = NULL;
                return 1; // Swallowed
            }
        }
        else if (wParam == WM_MOUSEMOVE) {
            if (g_TargetHwnd && IsWindow(g_TargetHwnd)) {
                int dx = pMouse->pt.x - g_StartMousePos.x;
                int dy = pMouse->pt.y - g_StartMousePos.y;

                if (g_Dragging) {
                    int x = g_StartWindowRect.left + dx;
                    int y = g_StartWindowRect.top + dy;
                    int w = g_StartWindowRect.right - g_StartWindowRect.left;
                    int h = g_StartWindowRect.bottom - g_StartWindowRect.top;
                    
                    {
                        std::lock_guard<std::mutex> lock(g_MoveMutex);
                        g_MoveData.hwnd = g_TargetHwnd;
                        g_MoveData.x = x;
                        g_MoveData.y = y;
                        g_MoveData.w = w;
                        g_MoveData.h = h;
                        g_MoveData.requested = true;
                    }
                    SetEvent(g_hMoveEvent);
                }
                else if (g_Resizing) {
                    int nl = g_StartWindowRect.left;
                    int nt = g_StartWindowRect.top;
                    int nr = g_StartWindowRect.right;
                    int nb = g_StartWindowRect.bottom;
                    
                    if (g_ResizeEdges[0]) nl += dx;
                    if (g_ResizeEdges[1]) nt += dy;
                    if (g_ResizeEdges[2]) nr += dx;
                    if (g_ResizeEdges[3]) nb += dy;
                    
                    // Min dimensions 150x100
                    if (nr - nl < 150) {
                        if (g_ResizeEdges[0]) nl = nr - 150;
                        else nr = nl + 150;
                    }
                    if (nb - nt < 100) {
                        if (g_ResizeEdges[1]) nt = nb - 100;
                        else nb = nt + 100;
                    }
                    
                    {
                        std::lock_guard<std::mutex> lock(g_MoveMutex);
                        g_MoveData.hwnd = g_TargetHwnd;
                        g_MoveData.x = nl;
                        g_MoveData.y = nt;
                        g_MoveData.w = nr - nl;
                        g_MoveData.h = nb - nt;
                        g_MoveData.requested = true;
                    }
                    SetEvent(g_hMoveEvent);
                }
            }
        }
    }
    return CallNextHookEx(NULL, nCode, wParam, lParam);
}

// Entry Point
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    // 1. Single Instance Guard
    HANDLE hMutex = CreateMutexA(NULL, TRUE, "Global\\AltDragResizerMutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxA(NULL, "Alt-Drag Resizer is already running in the system tray.", "Alt-Drag Resizer", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    // Create synchronization event (auto-reset, initially non-signaled)
    g_hMoveEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!g_hMoveEvent) {
        MessageBoxA(NULL, "Failed to create move event.", "Error", MB_OK | MB_ICONERROR);
        CloseHandle(hMutex);
        return 1;
    }

    // Start Window Move Worker Thread
    g_MoveThreadShutdown = false;
    g_hMoveThread = CreateThread(NULL, 0, WindowMoveThreadProc, NULL, 0, NULL);
    if (!g_hMoveThread) {
        MessageBoxA(NULL, "Failed to create window move thread.", "Error", MB_OK | MB_ICONERROR);
        CloseHandle(g_hMoveEvent);
        CloseHandle(hMutex);
        return 1;
    }

    // 2. Register Helper Window Class
    WNDCLASSEXA wc = { 0 };
    wc.cbSize = sizeof(WNDCLASSEXA);
    wc.lpfnWndProc = HelperWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = "AltDragResizerHelperClass";
    
    if (!RegisterClassExA(&wc)) {
        MessageBoxA(NULL, "Failed to register helper window class.", "Error", MB_OK | MB_ICONERROR);
        g_MoveThreadShutdown = true;
        SetEvent(g_hMoveEvent);
        WaitForSingleObject(g_hMoveThread, 2000);
        CloseHandle(g_hMoveThread);
        CloseHandle(g_hMoveEvent);
        CloseHandle(hMutex);
        return 1;
    }

    // 3. Create Helper Window (hidden)
    g_hHelperWnd = CreateWindowExA(0, "AltDragResizerHelperClass", "Alt-Drag Resizer Helper", 
                                  0, 0, 0, 0, 0, HWND_MESSAGE, NULL, hInstance, NULL);
    
    if (!g_hHelperWnd) {
        MessageBoxA(NULL, "Failed to create helper window.", "Error", MB_OK | MB_ICONERROR);
        g_MoveThreadShutdown = true;
        SetEvent(g_hMoveEvent);
        WaitForSingleObject(g_hMoveThread, 2000);
        CloseHandle(g_hMoveThread);
        CloseHandle(g_hMoveEvent);
        CloseHandle(hMutex);
        return 1;
    }

    // 4. Show Instructions Box if not launched with --startup
    if (!HasStartupFlag()) {
        ShowInstructionsBox(g_hHelperWnd);
    }

    // 5. Start Hook Thread
    g_hHookThread = CreateThread(NULL, 0, HookThreadProc, NULL, 0, &g_HookThreadId);
    if (!g_hHookThread) {
        MessageBoxA(NULL, "Failed to create hook thread.", "Error", MB_OK | MB_ICONERROR);
        DestroyWindow(g_hHelperWnd);
        g_MoveThreadShutdown = true;
        SetEvent(g_hMoveEvent);
        WaitForSingleObject(g_hMoveThread, 2000);
        CloseHandle(g_hMoveThread);
        CloseHandle(g_hMoveEvent);
        CloseHandle(hMutex);
        return 1;
    }

    // 6. Main Message Loop (GUI/Tray Thread)
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // 7. Cleanup
    if (g_HookThreadId) {
        PostThreadMessage(g_HookThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hHookThread, 2000);
        CloseHandle(g_hHookThread);
    }
    
    if (g_hMoveThread) {
        g_MoveThreadShutdown = true;
        SetEvent(g_hMoveEvent);
        WaitForSingleObject(g_hMoveThread, 2000);
        CloseHandle(g_hMoveThread);
    }
    if (g_hMoveEvent) {
        CloseHandle(g_hMoveEvent);
    }
    
    CloseHandle(hMutex);
    return (int)msg.wParam;
}

// Hook Thread Procedure
DWORD WINAPI HookThreadProc(LPVOID lpParam) {
    g_hMouseHook = SetWindowsHookEx(WH_MOUSE_LL, MouseHookProc, GetModuleHandle(NULL), 0);
    if (!g_hMouseHook) {
        PostMessage(g_hHelperWnd, WM_CLOSE, 0, 0);
        return 1;
    }
    
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    
    UnhookWindowsHookEx(g_hMouseHook);
    return 0;
}

// Window Move Worker Thread Procedure
DWORD WINAPI WindowMoveThreadProc(LPVOID lpParam) {
    while (true) {
        WaitForSingleObject(g_hMoveEvent, INFINITE);
        if (g_MoveThreadShutdown.load()) {
            break;
        }
        
        WindowMoveData data;
        {
            std::lock_guard<std::mutex> lock(g_MoveMutex);
            if (g_MoveData.requested) {
                data = g_MoveData;
                g_MoveData.requested = false;
            }
        }
        
        if (data.requested && data.hwnd && IsWindow(data.hwnd)) {
            SetWindowPos(data.hwnd, NULL, data.x, data.y, data.w, data.h, 
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
    return 0;
}

// Window Procedure for Helper Window (Tray Icon and Hotkey)
LRESULT CALLBACK HelperWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE: {
            // Register hotkey
            RegisterHotKey(hWnd, ID_HOTKEY_CLOSE, MOD_CONTROL | MOD_ALT, 'Q');
            
            // Create and register Tray Icon
            g_NID.cbSize = sizeof(NOTIFYICONDATAA);
            g_NID.hWnd = hWnd;
            g_NID.uID = IDI_TRAY_ICON;
            g_NID.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            g_NID.uCallbackMessage = WM_TRAYICON;
            g_hTrayIcon = CreateDynamicIcon(g_Enabled);
            g_NID.hIcon = g_hTrayIcon;
            strcpy_s(g_NID.szTip, "Alt-Drag Resizer (Enabled)");
            
            Shell_NotifyIconA(NIM_ADD, &g_NID);
            break;
        }
        case WM_DESTROY: {
            UnregisterHotKey(hWnd, ID_HOTKEY_CLOSE);
            Shell_NotifyIconA(NIM_DELETE, &g_NID);
            if (g_hTrayIcon) {
                DestroyIcon(g_hTrayIcon);
            }
            PostQuitMessage(0);
            break;
        }
        case WM_HOTKEY: {
            if (wParam == ID_HOTKEY_CLOSE) {
                if (g_Enabled) {
                    HWND hwnd = GetTopLevelWindowUnderCursor();
                    if (IsValidWindow(hwnd)) {
                        PostMessage(hwnd, WM_CLOSE, 0, 0);
                    }
                }
            }
            break;
        }
        case WM_TRAYICON: {
            if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP) {
                POINT curPoint;
                GetCursorPos(&curPoint);
                
                HMENU hMenu = CreatePopupMenu();
                if (hMenu) {
                    AppendMenuA(hMenu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_HEADER, "Alt-Drag Resizer v1.0");
                    AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
                    
                    UINT enabledFlags = MF_STRING;
                    if (g_Enabled) enabledFlags |= MF_CHECKED;
                    AppendMenuA(hMenu, enabledFlags, IDM_ENABLED, "Enabled");
                    
                    UINT startupFlags = MF_STRING;
                    if (IsRunAtStartupEnabled()) startupFlags |= MF_CHECKED;
                    AppendMenuA(hMenu, startupFlags, IDM_STARTUP, "Run at Startup");
                    
                    AppendMenuA(hMenu, MF_STRING, IDM_ABOUT, "Instructions...");
                    AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
                    AppendMenuA(hMenu, MF_STRING, IDM_EXIT, "Exit");
                    
                    SetForegroundWindow(hWnd);
                    TrackPopupMenu(hMenu, TPM_LEFTALIGN | TPM_RIGHTBUTTON, curPoint.x, curPoint.y, 0, hWnd, NULL);
                    DestroyMenu(hMenu);
                }
            }
            else if (lParam == WM_LBUTTONDBLCLK) {
                g_Enabled = !g_Enabled;
                UpdateTrayIconTip();
            }
            break;
        }
        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            switch (wmId) {
                case IDM_ENABLED: {
                    g_Enabled = !g_Enabled;
                    UpdateTrayIconTip();
                    break;
                }
                case IDM_STARTUP: {
                    bool startup = IsRunAtStartupEnabled();
                    SetRunAtStartup(!startup);
                    break;
                }
                case IDM_ABOUT: {
                    ShowInstructionsBox(hWnd);
                    break;
                }
                case IDM_EXIT: {
                    DestroyWindow(hWnd);
                    break;
                }
            }
            break;
        }
        default:
            return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

// Generate the custom tray icon vector at runtime using Win32 GDI
HICON CreateDynamicIcon(bool enabled) {
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    
    HDC hdc = GetDC(NULL);
    HDC hdcMem = CreateCompatibleDC(hdc);
    HBITMAP hBitmap = CreateCompatibleBitmap(hdc, cx, cy);
    
    HGDIOBJ hOld = SelectObject(hdcMem, hBitmap);
    
    COLORREF circleColor = enabled ? RGB(99, 102, 241) : RGB(100, 116, 139); // Indigo Blue vs Slate Gray
    COLORREF arrowColor = enabled ? RGB(255, 255, 255) : RGB(203, 213, 225); // White vs Light Slate
    
    RECT rc = { 0, 0, cx, cy };
    FillRect(hdcMem, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    
    HBRUSH hCircleBrush = CreateSolidBrush(circleColor);
    HGDIOBJ hOldBrush = SelectObject(hdcMem, hCircleBrush);
    HPEN hCirclePen = CreatePen(PS_SOLID, 1, circleColor);
    HGDIOBJ hOldPen = SelectObject(hdcMem, hCirclePen);
    
    // Draw outer circle
    Ellipse(hdcMem, 0, 0, cx, cy);
    
    // Draw crosshair arrows
    HPEN hArrowPen = CreatePen(PS_SOLID, 2, arrowColor);
    SelectObject(hdcMem, hArrowPen);
    
    // Horizontal and vertical core lines
    MoveToEx(hdcMem, cx/2, 2, NULL);
    LineTo(hdcMem, cx/2, cy - 2);
    MoveToEx(hdcMem, 2, cy/2, NULL);
    LineTo(hdcMem, cx - 2, cy/2);
    
    // Arrowheads
    MoveToEx(hdcMem, cx/2 - 2, 4, NULL); LineTo(hdcMem, cx/2, 2); LineTo(hdcMem, cx/2 + 2, 4);
    MoveToEx(hdcMem, cx/2 - 2, cy - 4, NULL); LineTo(hdcMem, cx/2, cy - 2); LineTo(hdcMem, cx/2 + 2, cy - 4);
    MoveToEx(hdcMem, 4, cy/2 - 2, NULL); LineTo(hdcMem, 2, cy/2); LineTo(hdcMem, 4, cy/2 + 2);
    MoveToEx(hdcMem, cx - 4, cy/2 - 2, NULL); LineTo(hdcMem, cx - 2, cy/2); LineTo(hdcMem, cx - 4, cy/2 + 2);
    
    // Cleanup GDI elements
    SelectObject(hdcMem, hOldPen);
    DeleteObject(hArrowPen);
    DeleteObject(hCirclePen);
    SelectObject(hdcMem, hOldBrush);
    DeleteObject(hCircleBrush);
    SelectObject(hdcMem, hOld);
    
    // Create Transparency Mask
    HBITMAP hMonoBitmap = CreateBitmap(cx, cy, 1, 1, NULL);
    HDC hdcMask = CreateCompatibleDC(hdc);
    HGDIOBJ hOldMask = SelectObject(hdcMask, hMonoBitmap);
    
    FillRect(hdcMask, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH)); // Transparent background
    HBRUSH hBlackBrush = (HBRUSH)GetStockObject(BLACK_BRUSH);
    SelectObject(hdcMask, hBlackBrush);
    HPEN hBlackPen = (HPEN)GetStockObject(BLACK_PEN);
    SelectObject(hdcMask, hBlackPen);
    
    // Circle is opaque
    Ellipse(hdcMask, 0, 0, cx, cy);
    
    SelectObject(hdcMask, hOldMask);
    DeleteDC(hdcMask);
    
    ICONINFO ii = { 0 };
    ii.fIcon = TRUE;
    ii.hbmMask = hMonoBitmap;
    ii.hbmColor = hBitmap;
    
    HICON hIcon = CreateIconIndirect(&ii);
    
    DeleteObject(hBitmap);
    DeleteObject(hMonoBitmap);
    DeleteDC(hdcMem);
    ReleaseDC(NULL, hdc);
    
    return hIcon;
}

// Update the icon and tip when enabled status changes
void UpdateTrayIconTip() {
    HICON hOldIcon = g_hTrayIcon;
    g_hTrayIcon = CreateDynamicIcon(g_Enabled);
    g_NID.hIcon = g_hTrayIcon;
    
    if (g_Enabled) {
        strcpy_s(g_NID.szTip, "Alt-Drag Resizer (Enabled)");
    } else {
        strcpy_s(g_NID.szTip, "Alt-Drag Resizer (Disabled)");
    }
    
    Shell_NotifyIconA(NIM_MODIFY, &g_NID);
    
    if (hOldIcon) {
        DestroyIcon(hOldIcon);
    }
}

// Instructions Dialog Box
void ShowInstructionsBox(HWND hWnd) {
    MessageBoxA(hWnd,
        "Alt-Drag Resizer is running in the background!\n\n"
        "• Hold ALT + Left Click & Drag to MOVE windows.\n"
        "• Hold ALT + Right Click & Drag to RESIZE windows.\n"
        "  (Clicking in different quadrants resizes different edges/corners.)\n"
        "• Tap ESCAPE while dragging/resizing to CANCEL and restore the window.\n"
        "• Press CTRL + ALT + Q to CLOSE the window under your mouse.\n\n"
        "Toggle settings, startup, or exit via the system tray icon.",
        "Alt-Drag Resizer Instructions",
        MB_OK | MB_ICONINFORMATION);
}

// Check if registry startup entry exists
bool IsRunAtStartupEnabled() {
    HKEY hKey;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD type;
        char value[MAX_PATH];
        DWORD size = sizeof(value);
        LONG res = RegQueryValueExA(hKey, "AltDragResizer", NULL, &type, (LPBYTE)value, &size);
        RegCloseKey(hKey);
        return (res == ERROR_SUCCESS);
    }
    return false;
}

// Register or unregister startup execution
void SetRunAtStartup(bool enable) {
    HKEY hKey;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_WRITE, &hKey) == ERROR_SUCCESS) {
        if (enable) {
            char path[MAX_PATH];
            GetModuleFileNameA(NULL, path, MAX_PATH);
            std::string runCmd = std::string("\"") + path + "\" --startup";
            RegSetValueExA(hKey, "AltDragResizer", 0, REG_SZ, (const BYTE*)runCmd.c_str(), runCmd.length() + 1);
        } else {
            RegDeleteValueA(hKey, "AltDragResizer");
        }
        RegCloseKey(hKey);
    }
}

// Check command line arguments for --startup flag
bool HasStartupFlag() {
    int numArgs = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &numArgs);
    if (argv) {
        for (int i = 1; i < numArgs; ++i) {
            if (wcscmp(argv[i], L"--startup") == 0 || wcscmp(argv[i], L"-s") == 0) {
                LocalFree(argv);
                return true;
            }
        }
        LocalFree(argv);
    }
    return false;
}
