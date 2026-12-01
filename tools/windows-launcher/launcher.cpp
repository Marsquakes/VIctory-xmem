// SPDX-License-Identifier: GPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <string>
#include <vector>
#include <filesystem>
namespace fs = std::filesystem;

static void message(const wchar_t* text, UINT icon = MB_ICONINFORMATION) {
    MessageBoxW(nullptr, text, L"VIctory xmem Windows", MB_OK | icon);
}
// Windows command-line quoting: preserve backslashes before quotes/end.
static std::wstring quote(const std::wstring& s) {
    std::wstring out = L"\""; size_t slash = 0;
    for (wchar_t ch : s) {
        if (ch == L'\\') { ++slash; continue; }
        out.append(ch == L'"' ? 2 * slash + 1 : slash, L'\\');
        slash = 0; out.push_back(ch);
    }
    out.append(2 * slash, L'\\'); return out + L"\"";
}
static bool start(const fs::path& exe, const std::wstring& args, bool wait, DWORD* code) {
    std::wstring command = quote(exe.wstring()) + L" " + args;
    std::vector<wchar_t> buffer(command.begin(), command.end()); buffer.push_back(0);
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    auto dir = exe.parent_path().wstring();
    if (!CreateProcessW(exe.c_str(), buffer.data(), nullptr, nullptr, FALSE,
        wait ? CREATE_NO_WINDOW : CREATE_NEW_CONSOLE, nullptr, dir.c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    bool ok = true;
    if (wait) {
        ok = WaitForSingleObject(pi.hProcess, 15000) == WAIT_OBJECT_0 &&
             GetExitCodeProcess(pi.hProcess, code);
    }
    CloseHandle(pi.hProcess); return ok;
}
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        std::vector<wchar_t> path(32768);
        DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (!n || n >= path.size()) { message(L"Cannot locate launcher.", MB_ICONERROR); return 1; }
        fs::path runtime = fs::path(std::wstring(path.data(), n)).parent_path() / L"victory.exe";
        if (!fs::is_regular_file(runtime)) { message(L"victory.exe is missing.", MB_ICONERROR); return 1; }
        DWORD code = 2;
        if (!start(runtime, L"native-backend-status", true, &code) || code != 0) {
            message(L"This is a development build. The stock Windows game backend is not ready. No game will be launched.", MB_ICONWARNING);
            return 2;
        }
        std::vector<wchar_t> game(32768);
        OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = L"Game executable (game_scarlett_master.exe)\0game_scarlett_master.exe\0\0";
        ofn.lpstrFile = game.data(); ofn.nMaxFile = DWORD(game.size());
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        ofn.lpstrTitle = L"Select the executable from your own game dump";
        if (!GetOpenFileNameW(&ofn)) return 0;
        fs::path selected(game.data());
        if (_wcsicmp(selected.filename().c_str(), L"game_scarlett_master.exe") != 0) {
            message(L"Select game_scarlett_master.exe.", MB_ICONERROR); return 1;
        }
        if (!SetEnvironmentVariableW(L"VICTORY_GAME_DIR", selected.parent_path().c_str())) {
            message(L"Cannot configure game directory.", MB_ICONERROR); return 1;
        }
        if (!start(runtime, L"run " + quote(selected.wstring()) + L" --execute --console series-s", false, nullptr)) {
            message(L"Could not start VIctory.", MB_ICONERROR); return 1;
        }
        return 0;
    } catch (...) { message(L"Launcher could not initialize.", MB_ICONERROR); return 1; }
}
