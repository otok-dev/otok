// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

// otok-test-child: the program run_process starts in tests/unit/process_test.cpp. It reports what it
// received, so the tests see the argument vector, environment, working directory and streams from
// the child's side. Everything is written as UTF-8 bytes, one item per line.
//
//   args A...     prints each argument
//   env NAME...   prints the value of each variable, or <unset>
//   env-all       prints every NAME=value of the environment
//   cwd           prints the working directory
//   stdin         prints the number of bytes on standard input
//   stderr TEXT   writes TEXT to standard error
//   bytes N       writes N bytes 'x' to standard output
//   exit N        exits with code N
//   abort         terminates abnormally (a signal on POSIX)
//   job           Windows: prints the limits otok sets of the job it runs in (kill-on-close, die-on-exception), or none
//   error-mode    Windows: prints the error mode it inherited (fail-critical-errors, no-gp-fault-box, no-open-file-box)
//   jobserver     POSIX: takes a token from descriptor 3, gives it back to descriptor 4 and prints it
//   semaphore N   Windows: opens the semaphore named N and prints opened, or the error
//   traverse D    Windows: opens the directory D to pass through it and prints opened, or the error
//   list D        Windows: opens the directory D to list it and prints opened, or the error
//   find API P    Windows: FindFirstFile (API A, W, ExA or ExW) of P, then FindNextFile, and prints the names found, or
//                 the error
//   symlink API L T file|dir  Windows: CreateSymbolicLink (API A or W) of the link L to T, then prints the link's kind, its
//                 flag (relative or absolute), substitute name and print name, or the error
//   brokering     Windows: prints whether file functions refused may be brokered (brokered or skipped) in this
//                 thread and in a new one
//   connect       Windows: connects to 192.0.2.1:80 (TEST-NET, never answers) and prints the Winsock error, or
//                 timeout after 2 s (an AppContainer without capabilities is refused at once: 10013)
//
// A first argument naming an existing file is a script it was started for as an interpreter (tests/unit/builder_test.cpp):
// it prints `script <file name>` and runs the command that follows.

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#   include <winsock2.h>
#   include <ws2tcpip.h>
#   include <fcntl.h>
#   include <io.h>
#   include <windows.h>
#   include <winioctl.h>
#   pragma comment(lib, "ws2_32.lib")
#else
#   include <unistd.h>
extern char** environ;
#endif

namespace {

std::string utf8(std::filesystem::path const& p)
{
    std::u8string const s = p.u8string();
    return {reinterpret_cast<char const*>(s.data()), s.size()};
}

#ifdef _WIN32
std::string utf8(std::wstring const& w)
{
    return utf8(std::filesystem::path{w});
}
#endif

std::vector<std::string> environment()
{
    std::vector<std::string> vars;
#ifdef _WIN32
    wchar_t* block = ::GetEnvironmentStringsW();
    for (wchar_t const* p = block; *p; p += std::wcslen(p) + 1) {
        if (*p != L'=') vars.push_back(utf8(std::wstring{p}));  // skip the hidden "=C:=C:\..." entries
    }
    ::FreeEnvironmentStringsW(block);
#else
    for (char** p = environ; *p; ++p) vars.emplace_back(*p);
#endif
    return vars;
}

int run(std::vector<std::string> args)
{
    if (args.empty()) return 100;
    std::error_code ec;
    if (std::filesystem::is_regular_file(std::filesystem::path{std::u8string{args[0].begin(), args[0].end()}}, ec)) {
        std::cout << "script " << utf8(std::filesystem::path{std::u8string{args[0].begin(), args[0].end()}}.filename()) << '\n';
        args.erase(args.begin());
        if (args.empty()) return 0;
    }
    std::string const& command = args[0];
    if (command == "args") {
        for (std::size_t i = 1; i < args.size(); ++i) std::cout << args[i] << '\n';
    } else if (command == "env") {
        auto const vars = environment();
        for (std::size_t i = 1; i < args.size(); ++i) {
            std::string value = "<unset>";
            for (std::string const& v : vars) {
                if (v.size() > args[i].size() && v.compare(0, args[i].size(), args[i]) == 0 && v[args[i].size()] == '=') {
                    value = v.substr(args[i].size() + 1);
                }
            }
            std::cout << value << '\n';
        }
    } else if (command == "env-all") {
        for (std::string const& v : environment()) std::cout << v << '\n';
    } else if (command == "cwd") {
        std::cout << utf8(std::filesystem::current_path()) << '\n';
    } else if (command == "stdin") {
        std::size_t count = 0;
        while (std::cin.get() != std::char_traits<char>::eof()) ++count;
        std::cout << count << '\n';
    } else if (command == "stderr" && args.size() == 2) {
        std::cerr << args[1] << '\n';
    } else if (command == "bytes" && args.size() == 2) {
        std::cout << std::string(std::stoul(args[1]), 'x');
    } else if (command == "exit" && args.size() == 2) {
        return std::stoi(args[1]);
    } else if (command == "abort") {
        std::abort();
#ifdef _WIN32
    } else if (command == "job") {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        BOOL in_job = FALSE;
        if (!::IsProcessInJob(::GetCurrentProcess(), nullptr, &in_job) || !in_job
            || !::QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof limits, nullptr)) {
            std::cout << "none\n";
            return 0;
        }
        DWORD const flags = limits.BasicLimitInformation.LimitFlags;
        if (flags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) std::cout << "kill-on-close\n";
        if (flags & JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION) std::cout << "die-on-exception\n";
    } else if (command == "copy-self" && args.size() == 2) {
        // a program made by a process (in a container: with the Low label it leaves, decision 181)
        wchar_t self[MAX_PATH];
        DWORD const n = ::GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::filesystem::path const to{std::u8string{args[1].begin(), args[1].end()}};
        std::cout << (n && ::CopyFileW(self, to.c_str(), FALSE) ? std::string{"copied"} : std::to_string(::GetLastError())) << '\n';
    } else if (command == "write" && args.size() == 2) {
        // whether this process may make a file there (a Low process may not in a directory of Medium)
        std::filesystem::path const file{std::u8string{args[1].begin(), args[1].end()}};
        HANDLE const h = ::CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        std::cout << (h != INVALID_HANDLE_VALUE ? std::string{"written"} : std::to_string(::GetLastError())) << '\n';
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    } else if (command == "bad-handle" && args.size() == 2) {
        // a handle that is not one used ("wait", "set") or closed ("close"), with strict handle checks: the kernel raises
        // STATUS_INVALID_HANDLE for the first two (not for a close), which ends the process (otok-sandbox.dll notes it, decision 180)
        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strict{};
        strict.RaiseExceptionOnInvalidHandleReference = 1;
        strict.HandleExceptionsPermanentlyEnabled = 1;
        if (!::SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy, &strict, sizeof strict)) {
            std::cout << "no-policy " << ::GetLastError() << '\n';
            return 0;
        }
        HANDLE const bad = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x7ff4));
        if (args[1] == "close") ::CloseHandle(bad);
        else if (args[1] == "wait") ::WaitForSingleObject(bad, 0);
        else ::SetEvent(bad);
        std::cout << "survived\n";
    } else if (command == "error-mode") {
        UINT const mode = ::GetErrorMode();
        if (mode & SEM_FAILCRITICALERRORS) std::cout << "fail-critical-errors\n";
        if (mode & SEM_NOGPFAULTERRORBOX) std::cout << "no-gp-fault-box\n";
        if (mode & SEM_NOOPENFILEERRORBOX) std::cout << "no-open-file-box\n";
    } else if ((command == "traverse" || command == "list") && args.size() == 2) {
        std::filesystem::path const dir{std::u8string{args[1].begin(), args[1].end()}};
        HANDLE const h = ::CreateFileW(dir.c_str(), command == "traverse" ? SYNCHRONIZE | FILE_TRAVERSE : SYNCHRONIZE | FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        std::cout << (h != INVALID_HANDLE_VALUE ? std::string{"opened"} : std::to_string(::GetLastError())) << '\n';
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    } else if (command == "brokering") {
        // whether kernelbase may hand a refused file function to the broker of packaged apps, in this thread and in a new
        // one: SkipFileAPIBrokering, bit 15 of the TEB's SameTebFlags (x64), which otok-sandbox.dll sets in a container
        auto const brokered = [] {
            auto const flags = *reinterpret_cast<USHORT const*>(reinterpret_cast<unsigned char const*>(::NtCurrentTeb()) + 0x17EE);
            return (flags & 0x8000) ? "skipped" : "brokered";
        };
        std::string other;
        std::thread{[&] { other = brokered(); }}.join();
        std::cout << brokered() << ' ' << other << '\n';
    } else if (command == "final" && args.size() == 2) {
        // the path GetFinalPathNameByHandleW gives a file (otok-sandbox.dll gives it through a virtual drive)
        std::filesystem::path const file{std::u8string{args[1].begin(), args[1].end()}};
        HANDLE const h = ::CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::cout << ::GetLastError() << '\n';
            return 0;
        }
        wchar_t final_path[2048];
        DWORD const n = ::GetFinalPathNameByHandleW(h, final_path, 2048, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        ::CloseHandle(h);
        std::cout << (n && n < 2048 ? utf8(std::wstring{final_path, n}) : std::string{"?"}) << '\n';
    } else if (command == "long" && args.size() == 2) {
        // GetLongPathNameW of a path, in place as LLVM calls it for its own program (otok-sandbox.dll keeps a path with no
        // short name the container cannot expand)
        std::filesystem::path const path{std::u8string{args[1].begin(), args[1].end()}};
        std::wstring buffer = path.wstring();
        buffer.resize(2048);
        DWORD const n = ::GetLongPathNameW(buffer.c_str(), buffer.data(), 2048);
        std::cout << (n && n < 2048 ? utf8(std::wstring{buffer.c_str(), n}) : std::to_string(::GetLastError())) << '\n';
    } else if (command == "find" && args.size() == 3) {
        // FindFirstFile of one name through the API named (A, W, ExA, ExW; kernelbase reaches the directory by other ways
        // on other builds of Windows), as b2 finds the canonical name of each component of a path: the entry's name,
        // whether it is a directory, then what FindNextFile of the same kind says
        std::string const& api = args[1];
        bool const wide = api == "W" || api == "ExW";
        bool const ex = api == "ExA" || api == "ExW";
        if (!wide && !ex && api != "A") return 2;
        WIN32_FIND_DATAA a{};
        WIN32_FIND_DATAW w{};
        std::wstring const wide_name = std::filesystem::path{std::u8string{args[2].begin(), args[2].end()}}.wstring();
        HANDLE const h = wide ? (ex ? ::FindFirstFileExW(wide_name.c_str(), FindExInfoBasic, &w, FindExSearchNameMatch, nullptr, 0)
                                    : ::FindFirstFileW(wide_name.c_str(), &w))
                              : (ex ? ::FindFirstFileExA(args[2].c_str(), FindExInfoStandard, &a, FindExSearchNameMatch, nullptr, 0)
                                    : ::FindFirstFileA(args[2].c_str(), &a));
        if (h == INVALID_HANDLE_VALUE) {
            std::cout << ::GetLastError() << '\n';
            return 0;
        }
        auto const name = [&] { return wide ? utf8(std::wstring{w.cFileName}) : std::string{a.cFileName}; };
        DWORD const attributes = wide ? w.dwFileAttributes : a.dwFileAttributes;
        std::cout << name() << ((attributes & FILE_ATTRIBUTE_DIRECTORY) ? " dir" : " file");
        while (wide ? ::FindNextFileW(h, &w) : ::FindNextFileA(h, &a)) std::cout << ' ' << name();
        std::cout << ' ' << ::GetLastError() << (::FindClose(h) ? " closed" : " not closed") << '\n';
    } else if (command == "symlink" && args.size() == 5) {
        // CreateSymbolicLinkW or A (otok-sandbox.dll makes the link itself where Windows 24H2 refuses a path on a letter of
        // otok's device map), then the link's reparse data: flags, substitute name, print name
        std::string const& api = args[1];
        if (api != "A" && api != "W") return 2;
        DWORD const flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (args[4] == "dir" ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
        std::wstring const link = std::filesystem::path{std::u8string{args[2].begin(), args[2].end()}}.wstring();
        std::wstring const target = std::filesystem::path{std::u8string{args[3].begin(), args[3].end()}}.wstring();
        BOOLEAN const made = api == "W" ? ::CreateSymbolicLinkW(link.c_str(), target.c_str(), flags)
                                        : ::CreateSymbolicLinkA(args[2].c_str(), args[3].c_str(), flags);
        if (!made) {
            std::cout << ::GetLastError() << '\n';
            return 0;
        }
        HANDLE const h = ::CreateFileW(link.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        std::vector<unsigned char> data(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
        DWORD got = 0;
        bool const read = h != INVALID_HANDLE_VALUE
                          && ::DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, data.data(), static_cast<DWORD>(data.size()), &got, nullptr);
        DWORD const attributes = ::GetFileAttributesW(link.c_str());
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
        if (!read || got < 20 || *reinterpret_cast<ULONG const*>(data.data()) != IO_REPARSE_TAG_SYMLINK) {
            std::cout << "not a symbolic link\n";
            return 0;
        }
        auto const field = [&](std::size_t at) { return *reinterpret_cast<USHORT const*>(data.data() + at); };
        auto const name = [&](USHORT offset, USHORT length) {
            return utf8(std::wstring{reinterpret_cast<wchar_t const*>(data.data() + 20 + offset), length / sizeof(wchar_t)});
        };
        ULONG const link_flags = *reinterpret_cast<ULONG const*>(data.data() + 16);
        std::cout << ((attributes & FILE_ATTRIBUTE_DIRECTORY) ? "dir" : "file") << ' ' << ((link_flags & 1) ? "relative" : "absolute") << ' '
                  << name(field(8), field(10)) << ' ' << name(field(12), field(14)) << '\n';
    } else if (command == "volume" && args.size() == 2) {
        // whether GetVolumeInformationW tells of a volume preserving case (perlglob lowercases names otherwise)
        std::filesystem::path const root{std::u8string{args[1].begin(), args[1].end()}};
        DWORD flags = 0;
        if (!::GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0)) std::cout << ::GetLastError() << '\n';
        else std::cout << ((flags & FILE_CASE_PRESERVED_NAMES) ? "preserves case" : "no case") << '\n';
    } else if (command == "semaphore" && args.size() == 2) {
        HANDLE const s = ::OpenSemaphoreW(SEMAPHORE_ALL_ACCESS, FALSE, std::filesystem::path{std::u8string{args[1].begin(), args[1].end()}}.c_str());
        std::cout << (s ? std::string{"opened"} : std::to_string(::GetLastError())) << '\n';
    } else if (command == "connect") {
        WSADATA data;
        ::WSAStartup(MAKEWORD(2, 2), &data);
        SOCKET const s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        u_long nonblocking = 1;
        ::ioctlsocket(s, FIONBIO, &nonblocking);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = ::htons(80);
        ::inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);
        if (::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0) {
            std::cout << "connected\n";
            return 0;
        }
        int error = ::WSAGetLastError();
        if (error == WSAEWOULDBLOCK) {
            fd_set writable, failed;
            FD_ZERO(&writable);
            FD_ZERO(&failed);
            FD_SET(s, &writable);
            FD_SET(s, &failed);
            timeval timeout{2, 0};
            if (::select(0, nullptr, &writable, &failed, &timeout) == 0) {
                std::cout << "timeout\n";
                return 0;
            }
            int length = sizeof error;
            ::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
        }
        std::cout << error << '\n';
#endif
#ifndef _WIN32
    } else if (command == "jobserver") {
        char token = 0;
        if (::read(3, &token, 1) != 1 || ::write(4, &token, 1) != 1) return 101;
        std::cout << token << '\n';
#endif
    } else {
        return 100;
    }
    return 0;
}

}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
{
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(utf8(std::wstring{argv[i]}));
    return run(args);
}
#else
int main(int argc, char** argv)
{
    return run(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
