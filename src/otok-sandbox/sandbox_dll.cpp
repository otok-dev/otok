// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

// otok-sandbox.dll (docs/PLAN.md decision 103): injected with Microsoft Detours into every process of a build that
// runs in otok's AppContainer. It answers what the container is refused but builds need, and only ever grants: every
// access still goes through the kernel's check, so a program bypassing these hooks gains nothing. Each hook is a
// finding of the probe (docs/tasks/windows-sandbox-appcontainer.md, section 3):
//   1. the null device, opened outside and duplicated;
//   2. named pipes retried in the container's LOCAL\ namespace;
//   3. the container added to explicit DACLs, NULL DACLs replaced, named objects made without security given the
//      user, SYSTEM and the container;
//   4. object directories (\BaseNamedObjects, the session's) redirected to the container's namespace;
//   5. QueryDosDeviceW answered from a drive table taken outside;
//   6. Cygwin's token default DACL and process DACL widened to the container;
//   7. drive roots and 8. the MountPointManager, opened outside with the least access and duplicated; a root's
//      attributes asked by name (NtQueryAttributesFile, xcopy's check of a drive) answered from that handle; the
//      ancestors of the work directory, exactly these, opened outside to pass through only (mkdir -p walks down them);
//   9. symbolic links (Cygwin's winpid.<n>) given the container;
//  10. MSVC's telemetry (VCTIP.EXE) not started: without the network it stalls the compiler for seconds;
//  11. otok's jobserver semaphore, made in the session's namespace and granted to the container, found there;
//  12. TEMP, TMP and LOCALAPPDATA, which CreateProcess rewrites for a container process, set back;
//  13. an ALPC client asking its server to be the user (cl /Zi /FS and mspdbsrv) asked again for the user in this
//      container, for the ports of the container's own RPC Control;
//  14. otok's device map (otok/core/virtual_drives: short letters for the cache and the work directories), which is not
//      inherited, set on every child before it runs: by the DLL itself outside a container, by otok's broker in one,
//      where a process may not set it;
//  15. GetFinalPathNameByHandleW giving a path under a virtual drive's directory through the letter, as the build named it
//      (realpath of Python, CMake, LLVM);
//  16. GetLongPathNameW refused for a path with no short name in it (it lists the ancestors, which the container may not
//      outside the cache: an NDK on another drive) giving the path back as it is (LLVM's programs expand their own);
//  17. FindFirstFile of one name refused (it lists the directory holding it) answered as the one entry found, from the
//      name's attributes (b2 finds the canonical name of each component of a path so), in each of the four exports, which
//      do not reach one another on every build of Windows; the ancestors of the toolchains
//      outside the cache handed as those of the work directory are (hook 8), for their attributes;
//  18. a listing of a directory on those ways, refused, showing the next names on them alone (b2 tells whether a file
//      exists by listing each of its ancestors).
//  19. the brokering of file functions turned off in every thread (SkipFileAPIBrokering of the TEB): kernelbase hands a
//      CreateFileW refused with ERROR_ACCESS_DENIED in a container (a directory opened as a file too, as clang tries
//      each include directory for <utility>) to windows.storage.onecore's broker of packaged apps, which throws a C++
//      exception inside; LLVM's handler of exceptions takes it for a crash. A process without a package has no broker.
//  20. symbolic links on a virtual drive, which CreateSymbolicLinkW of Windows 24H2 and newer refuses, made with
//      FSCTL_SET_REPARSE_POINT.
//  21. the exceptions of a handle that is not one (STATUS_INVALID_HANDLE, STATUS_HANDLE_NOT_CLOSABLE) as they are raised, and
//      every exception that ends the process, written into sandbox.log with where they were raised and the frames that
//      led there (docs/PLAN.md decision 180).
// The DLL passes itself and the payload (otok/core/sandbox_windows.hpp) to every child through CreateProcessW/A; a 32-bit
// child runs without it, noted in sandbox.log (docs/PLAN.md decision 173). Without a container in the payload
// (sandbox = false) it does 14, 15, 20 and 21 alone.

#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <sddl.h>

#include <detours/detours.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

#include "otok/core/sandbox_windows.hpp"

// Detours' helper for 32-bit children of a 64-bit process (rundll32 calls it by ordinal 1).
#pragma comment(linker, "/export:DetourFinishHelperProcess,@1,NONAME")

namespace {

using namespace otok::sandbox_windows;

constexpr NTSTATUS status_access_denied = static_cast<NTSTATUS>(0xC0000022L);
constexpr NTSTATUS status_object_name_not_found = static_cast<NTSTATUS>(0xC0000034L);
constexpr NTSTATUS status_object_name_collision = static_cast<NTSTATUS>(0xC0000035L);
constexpr ULONG file_opened = 1;

payload the_payload{};
char dll_path[MAX_PATH * 3];  // the ANSI path Detours writes into each child's import table
PSID container_sid;
std::vector<char> container_sid_buffer;
std::wstring container_objects;
std::wstring object_scope;  // the payload's: begins the first name of what is moved into the container's namespace

// --- the log of refusals ---------------------------------------------------------------------------------------------

thread_local bool in_log;

std::wstring_view view(UNICODE_STRING const* s)
{
    return s && s->Buffer ? std::wstring_view(s->Buffer, s->Length / sizeof(wchar_t)) : std::wstring_view();
}

std::wstring_view name_of(POBJECT_ATTRIBUTES oa)
{
    return oa ? view(oa->ObjectName) : std::wstring_view();
}

// A line of sandbox.log. At most 1000 lines per process count; one not `counted` is written whatever came before it.
void write_log(std::wstring_view what, std::wstring_view name, NTSTATUS status, bool counted = true)
{
    static LONG lines = 0;
    if (!the_payload.log[0] || in_log || (counted && InterlockedIncrement(&lines) > 1000)) return;
    in_log = true;
    HANDLE const file = ::CreateFileW(the_payload.log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        wchar_t exe[MAX_PATH];
        DWORD const n = ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring_view program(exe, n);
        if (auto const slash = program.rfind(L'\\'); slash != std::wstring_view::npos) program.remove_prefix(slash + 1);
        wchar_t status_text[16];
        ::swprintf_s(status_text, L"0x%08lx", static_cast<unsigned long>(status));
        std::wstring line = std::to_wstring(::GetCurrentProcessId());
        line.append(L" ").append(program).append(L" ").append(what).append(L" ").append(name).append(L" ")
            .append(status_text).append(L"\r\n");
        int const size = ::WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<std::size_t>(size), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), utf8.data(), size, nullptr, nullptr);
        DWORD written;
        ::WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        ::CloseHandle(file);
    }
    in_log = false;
}

// --- exceptions (21) -------------------------------------------------------------------------------------------------

constexpr DWORD status_invalid_handle = 0xC0000008L;
constexpr DWORD status_handle_not_closable = 0xC0000235L;
constexpr int max_frames = 16;

// The addresses of the faulting thread's frames, from its context, unwound by the tables of the images; the walk stops at
// the first address it cannot read. No C++ objects here: __try.
int frames_of(CONTEXT const* faulting, DWORD64 (&out)[max_frames])
{
    int n = 0;
#if defined(_M_X64)
    CONTEXT context = *faulting;
    __try {
        while (n < max_frames && context.Rip) {
            out[n++] = context.Rip;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION const function = ::RtlLookupFunctionEntry(context.Rip, &image, nullptr);
            if (!function) {  // a leaf function: the return address on top of the stack
                context.Rip = *reinterpret_cast<DWORD64 const*>(context.Rsp);
                context.Rsp += 8;
                continue;
            }
            PVOID handler_data = nullptr;
            DWORD64 establisher = 0;
            ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context.Rip, function, &context, &handler_data, &establisher, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
#else
    (void)faulting;
    (void)out;
#endif
    return n;
}

// "<module>+0x<offset>" of an address, "0x<address>" outside every image.
std::wstring code_place(DWORD64 address)
{
    wchar_t text[MAX_PATH + 40];
    PVOID base = nullptr;
    if (::RtlPcToFileHeader(reinterpret_cast<PVOID>(address), &base) && base) {
        wchar_t path[MAX_PATH];
        DWORD const n = ::GetModuleFileNameW(static_cast<HMODULE>(base), path, MAX_PATH);
        std::wstring_view name(path, n);
        if (auto const slash = name.rfind(L'\\'); slash != std::wstring_view::npos) name.remove_prefix(slash + 1);
        if (name.empty()) name = L"?";
        ::swprintf_s(text, L"%.*ls+0x%llx", static_cast<int>(name.size()), name.data(),
            static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(base)));
    } else
        ::swprintf_s(text, L"0x%llx", static_cast<unsigned long long>(address));
    return text;
}

// A line of sandbox.log for an exception: `what`, then where it was raised and the frames that led there, comma-separated,
// then its code: "<pid> <program> unhandled-exception ntdll.dll+0x9f2a4,KERNELBASE.dll+0x3c1e2,… 0xc0000008".
void log_exception(wchar_t const* what, EXCEPTION_POINTERS const* e)
{
    DWORD64 frames[max_frames]{};
    int const n = e->ContextRecord ? frames_of(e->ContextRecord, frames) : 0;
    std::wstring places = code_place(reinterpret_cast<DWORD64>(e->ExceptionRecord->ExceptionAddress));
    // the first frame is where it was raised again, unless the context is that of a caller (RaiseException)
    for (int i = 0; i < n; ++i)
        if (i || frames[i] != reinterpret_cast<DWORD64>(e->ExceptionRecord->ExceptionAddress)) places.append(L",").append(code_place(frames[i]));
    write_log(what, places, static_cast<NTSTATUS>(e->ExceptionRecord->ExceptionCode), false);
}

void log_exception_guarded(wchar_t const* what, EXCEPTION_POINTERS const* e)
{
    __try {
        log_exception(what, e);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Hook 21: the exceptions of a handle closed or used that is not one (the kernel raises them where strict handle checks are
// on, ntdll where a wait it makes fails: a handle closed twice, its number taken meanwhile by another object, closed
// under that one's owner), as they are raised, whether handled or not: at most 20 per process.
LONG WINAPI on_exception(EXCEPTION_POINTERS* e)
{
    static LONG logged = 0;
    DWORD const code = e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 0;
    if ((code == status_invalid_handle || code == status_handle_not_closable) && InterlockedIncrement(&logged) <= 20)
        log_exception_guarded(L"exception", e);
    return EXCEPTION_CONTINUE_SEARCH;
}

// ... and every exception that ends the process, which otok's job ends without a report (docs/PLAN.md decision 74): its
// status alone was all a build's failure told (docs/PLAN.md decision 180). The filter stays the process's top-level one:
// the filter a program sets (the startup code of MSVC sets one in every program, calling no other) is kept and called
// after the line is written, and what SetUnhandledExceptionFilter returns is the program's own previous one.
using set_unhandled_exception_filter_t = LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(LPTOP_LEVEL_EXCEPTION_FILTER);
set_unhandled_exception_filter_t real_set_unhandled_exception_filter;
LPTOP_LEVEL_EXCEPTION_FILTER program_filter;

LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS* e)
{
    if (e && e->ExceptionRecord) log_exception_guarded(L"unhandled-exception", e);
    LPTOP_LEVEL_EXCEPTION_FILTER const program = reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
        ::InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&program_filter), nullptr, nullptr));
    return program ? program(e) : EXCEPTION_CONTINUE_SEARCH;
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI hook_set_unhandled_exception_filter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    return reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
        ::InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&program_filter), reinterpret_cast<PVOID>(filter)));
}

// Before the hooks are attached, which attach SetUnhandledExceptionFilter (if found here) too.
void watch_exceptions()
{
    ::AddVectoredExceptionHandler(1, &on_exception);
    real_set_unhandled_exception_filter = reinterpret_cast<set_unhandled_exception_filter_t>(
        ::GetProcAddress(::GetModuleHandleW(L"kernelbase.dll"), "SetUnhandledExceptionFilter"));
    // a filter set before this DLL ran stays the program's
    if (real_set_unhandled_exception_filter) program_filter = real_set_unhandled_exception_filter(&on_unhandled_exception);
}

void log_denied(wchar_t const* what, POBJECT_ATTRIBUTES oa, ACCESS_MASK access, NTSTATUS status)
{
    wchar_t text[64];
    ::swprintf_s(text, L"%ls access=0x%lx", what, static_cast<unsigned long>(access));
    write_log(text, name_of(oa), status);
}

// --- names -----------------------------------------------------------------------------------------------------------

bool equals_ci(std::wstring_view s, std::wstring_view literal)
{
    return s.size() == literal.size() && ::_wcsnicmp(s.data(), literal.data(), s.size()) == 0;
}

bool starts_with_ci(std::wstring_view s, std::wstring_view prefix)
{
    return s.size() >= prefix.size() && ::_wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}

template <class Call>
NTSTATUS with_name(POBJECT_ATTRIBUTES oa, std::wstring const& name, Call call)
{
    auto const bytes = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    UNICODE_STRING string{bytes, bytes, const_cast<wchar_t*>(name.c_str())};
    OBJECT_ATTRIBUTES copy = *oa;
    copy.ObjectName = &string;
    return call(&copy);
}

bool is_null_device(POBJECT_ATTRIBUTES oa)
{
    if (!oa || oa->RootDirectory) return false;
    auto const name = name_of(oa);
    return equals_ci(name, L"\\??\\NUL") || equals_ci(name, L"\\Device\\Null") || equals_ci(name, L"\\??\\GLOBALROOT\\Device\\Null");
}

// \??\pipe\name → \??\pipe\LOCAL\name, the only pipe namespace an AppContainer may create in; a name relative to a
// directory handle (Cygwin opens its pipes relative to \Device\NamedPipe\) → LOCAL\name.
bool local_pipe_name(POBJECT_ATTRIBUTES oa, std::wstring& out)
{
    if (!oa) return false;
    auto const name = name_of(oa);
    if (oa->RootDirectory) {
        if (name.empty() || name.find(L'\\') != std::wstring_view::npos) return false;
        out = L"LOCAL\\";
        out.append(name);
        return true;
    }
    constexpr std::wstring_view prefix = L"\\??\\pipe\\";
    if (name.size() <= prefix.size() || !starts_with_ci(name, prefix) || starts_with_ci(name.substr(prefix.size()), L"LOCAL\\"))
        return false;
    out.assign(prefix).append(L"LOCAL\\").append(name.substr(prefix.size()));
    return true;
}

// \BaseNamedObjects\x, \Sessions\BNOLINKS\<n>\x, \Sessions\<n>\BaseNamedObjects\x → the container's namespace\x.
bool container_object_name(POBJECT_ATTRIBUTES oa, std::wstring& out)
{
    if (container_objects.empty() || !oa || oa->RootDirectory) return false;
    auto const name = name_of(oa);
    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    std::wstring const prefixes[] = {
        L"\\BaseNamedObjects\\",
        L"\\Sessions\\BNOLINKS\\" + std::to_wstring(session) + L"\\",
        L"\\Sessions\\" + std::to_wstring(session) + L"\\BaseNamedObjects\\",
    };
    for (auto const& prefix : prefixes)
        if (name.size() > prefix.size() && starts_with_ci(name, prefix)) {
            out = container_objects + L"\\";
            if (!object_scope.empty()) out.append(object_scope).append(L"-");
            out.append(name.substr(prefix.size()));
            return true;
        }
    return false;
}

// --- handles opened outside ------------------------------------------------------------------------------------------

bool give_duplicate(unsigned long long handle, PHANDLE out, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb)
{
    if (!handle) return false;
    BOOL const inherit = oa && (oa->Attributes & OBJ_INHERIT) != 0;
    if (!::DuplicateHandle(::GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(handle)), ::GetCurrentProcess(),
            out, 0, inherit, DUPLICATE_SAME_ACCESS))
        return false;
    iosb->Status = 0;
    iosb->Information = file_opened;
    return true;
}

// The handle of the drive root \??\X:\ opened outside (root_access), 0 for none or another name.
unsigned long long root_handle(POBJECT_ATTRIBUTES oa)
{
    if (!oa || oa->RootDirectory) return 0;
    auto const name = name_of(oa);
    if (name.size() != 7 || !starts_with_ci(name, L"\\??\\") || name[5] != L':' || name[6] != L'\\') return 0;
    wchar_t const letter = static_cast<wchar_t>(std::towupper(name[4]));
    if (letter < L'A' || letter > L'Z') return 0;
    return the_payload.roots[letter - L'A'];
}

// \??\X:\ asked with no more than root_access.
bool give_root(PHANDLE out, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb)
{
    if (access & ~root_access) return false;
    return give_duplicate(root_handle(oa), out, oa, iosb);
}

// The handle of an ancestor of the work directory opened outside (ancestor_access), 0 for any other name: the name must
// be one of the payload's whole (a backslash at its end aside), never something below or beside it.
unsigned long long ancestor_handle(POBJECT_ATTRIBUTES oa)
{
    if (!oa || oa->RootDirectory) return 0;
    auto name = name_of(oa);
    if (name.size() > 7 && name.back() == L'\\') name.remove_suffix(1);
    for (unsigned i = 0; i < the_payload.ancestor_count && i < max_ancestors; ++i)
        if (equals_ci(name, the_payload.ancestors[i].name)) return the_payload.ancestors[i].handle;
    return 0;
}

// An ancestor asked with no more than ancestor_access: to pass through it (mkdir -p walking down from the root).
bool give_ancestor(PHANDLE out, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb)
{
    if (access & ~ancestor_access) return false;
    return give_duplicate(ancestor_handle(oa), out, oa, iosb);
}

bool give_mountmgr(PHANDLE out, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb)
{
    if (!oa || oa->RootDirectory || (access & ~mountmgr_access) || !equals_ci(name_of(oa), L"\\??\\MountPointManager")) return false;
    return give_duplicate(the_payload.mountmgr, out, oa, iosb);
}

// --- security descriptors --------------------------------------------------------------------------------------------

// A security descriptor like `in` whose DACL grants the container too. Python's mkdir(mode=0o700) makes protected
// owner-only DACLs that would shut the container out of its own temporary directories; a NULL DACL opens an object to
// everyone but AppContainers, so it becomes Everyone + the container.
struct widened_sd
{
    SECURITY_DESCRIPTOR sd{};
    std::vector<char> acl;

    bool widen(PSECURITY_DESCRIPTOR in)
    {
        BOOL present = FALSE, defaulted = FALSE;
        PACL dacl = nullptr;
        if (!container_sid || !in || !::GetSecurityDescriptorDacl(in, &present, &dacl, &defaulted) || !present) return false;
        ::InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        if (!dacl) {
            SID_IDENTIFIER_AUTHORITY world = SECURITY_WORLD_SID_AUTHORITY;
            PSID everyone = nullptr;
            if (!::AllocateAndInitializeSid(&world, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &everyone)) return false;
            DWORD const size = sizeof(ACL) + 2 * sizeof(ACCESS_ALLOWED_ACE) + ::GetLengthSid(everyone) + ::GetLengthSid(container_sid);
            acl.assign(size, 0);
            auto const list = reinterpret_cast<PACL>(acl.data());
            ::InitializeAcl(list, size, ACL_REVISION);
            ::AddAccessAllowedAce(list, ACL_REVISION, GENERIC_ALL, everyone);
            ::AddAccessAllowedAce(list, ACL_REVISION, GENERIC_ALL, container_sid);
            ::FreeSid(everyone);
        }
        else {
            ACL_SIZE_INFORMATION info{};
            ::GetAclInformation(dacl, &info, sizeof info, AclSizeInformation);
            DWORD const size = info.AclBytesInUse + sizeof(ACCESS_ALLOWED_ACE) + ::GetLengthSid(container_sid);
            acl.assign(size, 0);
            auto const list = reinterpret_cast<PACL>(acl.data());
            ::InitializeAcl(list, size, ACL_REVISION);
            for (DWORD i = 0; i < info.AceCount; ++i) {
                void* ace = nullptr;
                if (::GetAce(dacl, i, &ace)) ::AddAce(list, ACL_REVISION, MAXDWORD, ace, static_cast<ACE_HEADER*>(ace)->AceSize);
            }
            ::AddAccessAllowedAceEx(list, ACL_REVISION, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, GENERIC_ALL, container_sid);
            SECURITY_DESCRIPTOR_CONTROL control = 0;
            DWORD revision = 0;
            ::GetSecurityDescriptorControl(in, &control, &revision);
            if (control & SE_DACL_PROTECTED) ::SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
            PSID owner = nullptr;
            if (::GetSecurityDescriptorOwner(in, &owner, &defaulted) && owner) ::SetSecurityDescriptorOwner(&sd, owner, defaulted);
        }
        ::SetSecurityDescriptorDacl(&sd, TRUE, reinterpret_cast<PACL>(acl.data()), FALSE);
        return true;
    }
};

// The security of named objects and pipes made without one: the defaults (NPFS's, the token's default DACL made in
// the container) leave the container out, which then could not open its own objects. From the payload's SIDs: a
// forked Cygwin child cannot always read its own token.
PSECURITY_DESCRIPTOR container_default_sd()
{
    static PSECURITY_DESCRIPTOR const sd = [] {
        PSECURITY_DESCRIPTOR result = nullptr;
        if (!the_payload.user_sid[0] || !the_payload.container_sid[0]) return result;
        std::wstring const sddl = std::wstring(L"D:(A;;GA;;;") + the_payload.user_sid + L")(A;;GA;;;SY)(A;;GA;;;" +
                                  the_payload.container_sid + L")";
        ::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &result, nullptr);
        return result;
    }();
    return sd;
}

// Object attributes with the container granted: a named object without security gets container_default_sd, one with
// a DACL gets the container added.
struct secured_attributes
{
    widened_sd wide;
    OBJECT_ATTRIBUTES copy{};

    POBJECT_ATTRIBUTES apply(POBJECT_ATTRIBUTES in, bool named_only = true)
    {
        if (!in || (named_only && name_of(in).empty())) return in;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!in->SecurityDescriptor) sd = named_only ? container_default_sd() : nullptr;
        else if (wide.widen(in->SecurityDescriptor)) sd = &wide.sd;
        if (!sd) return in;
        copy = *in;
        copy.SecurityDescriptor = sd;
        return &copy;
    }
};

// --- the hooks -------------------------------------------------------------------------------------------------------

using nt_create_file_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
    ULONG, ULONG, ULONG, PVOID, ULONG);
using nt_open_file_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);
using nt_create_named_pipe_file_t = NTSTATUS(NTAPI*)(PHANDLE, ULONG, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG, ULONG,
    ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, PLARGE_INTEGER);
using nt_directory_object_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
using nt_create_directory_object_ex_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, HANDLE, ULONG);
using nt_create_event_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG, BOOLEAN);
using nt_create_mutant_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, BOOLEAN);
using nt_create_semaphore_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, LONG, LONG);
using nt_open_semaphore_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
using nt_create_section_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
using nt_create_symbolic_link_object_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PUNICODE_STRING);
using nt_set_information_token_t = NTSTATUS(NTAPI*)(HANDLE, TOKEN_INFORMATION_CLASS, PVOID, ULONG);
using nt_set_security_object_t = NTSTATUS(NTAPI*)(HANDLE, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR);
using query_dos_device_w_t = DWORD(WINAPI*)(LPCWSTR, LPWSTR, DWORD);
using create_process_w_t = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID,
    LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
using create_process_a_t = BOOL(WINAPI*)(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID,
    LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION);

nt_create_file_t real_nt_create_file;
nt_open_file_t real_nt_open_file;
nt_create_named_pipe_file_t real_nt_create_named_pipe_file;
nt_directory_object_t real_nt_create_directory_object;
nt_create_directory_object_ex_t real_nt_create_directory_object_ex;
nt_directory_object_t real_nt_open_directory_object;
nt_create_event_t real_nt_create_event;
nt_create_mutant_t real_nt_create_mutant;
nt_create_semaphore_t real_nt_create_semaphore;
nt_open_semaphore_t real_nt_open_semaphore;
nt_create_section_t real_nt_create_section;
nt_create_symbolic_link_object_t real_nt_create_symbolic_link_object;
nt_set_information_token_t real_nt_set_information_token;
nt_set_security_object_t real_nt_set_security_object;
query_dos_device_w_t real_query_dos_device_w;
create_process_w_t real_create_process_w;
create_process_a_t real_create_process_a;

NTSTATUS NTAPI hook_nt_create_file(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb,
    PLARGE_INTEGER allocation, ULONG attributes, ULONG share, ULONG disposition, ULONG options, PVOID ea, ULONG ea_length)
{
    secured_attributes secured;
    oa = secured.apply(oa, false);
    NTSTATUS const status = real_nt_create_file(handle, access, oa, iosb, allocation, attributes, share, disposition, options, ea, ea_length);
    if (status == status_access_denied) {
        if (is_null_device(oa) && give_duplicate(the_payload.null_device, handle, oa, iosb)) return 0;
        if (give_mountmgr(handle, access, oa, iosb)) return 0;
        if ((disposition == FILE_OPEN || disposition == FILE_OPEN_IF) && give_root(handle, access, oa, iosb)) return 0;
        if ((disposition == FILE_OPEN || disposition == FILE_OPEN_IF) && give_ancestor(handle, access, oa, iosb)) return 0;
    }
    std::wstring local;
    if ((status == status_access_denied || status == status_object_name_not_found) && local_pipe_name(oa, local)) {
        NTSTATUS const retried = with_name(oa, local, [&](POBJECT_ATTRIBUTES named) {
            return real_nt_create_file(handle, access, named, iosb, allocation, attributes, share, disposition, options, ea, ea_length);
        });
        if (retried >= 0) return retried;
    }
    if (status == status_access_denied) log_denied(L"denied-create", oa, access, status);
    return status;
}

NTSTATUS NTAPI hook_nt_open_file(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb, ULONG share, ULONG options)
{
    NTSTATUS const status = real_nt_open_file(handle, access, oa, iosb, share, options);
    if (status == status_access_denied) {
        if (is_null_device(oa) && give_duplicate(the_payload.null_device, handle, oa, iosb)) return 0;
        if (give_mountmgr(handle, access, oa, iosb)) return 0;
        if (give_root(handle, access, oa, iosb)) return 0;
        if (give_ancestor(handle, access, oa, iosb)) return 0;
    }
    std::wstring local;
    if ((status == status_access_denied || status == status_object_name_not_found) && local_pipe_name(oa, local)) {
        NTSTATUS const retried = with_name(oa, local, [&](POBJECT_ATTRIBUTES named) {
            return real_nt_open_file(handle, access, named, iosb, share, options);
        });
        if (retried >= 0) return retried;
    }
    if (status == status_access_denied) log_denied(L"denied-open", oa, access, status);
    return status;
}

// The attributes of a drive root asked by name (GetFileAttributesW("C:\"), with which xcopy checks a drive): answered from
// the root opened outside, which holds FILE_READ_ATTRIBUTES; nothing more than hook 7 gives.
using nt_query_information_file_t = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
using nt_query_attributes_file_t = NTSTATUS(NTAPI*)(POBJECT_ATTRIBUTES, PVOID);
nt_query_information_file_t nt_query_information_file;
nt_query_attributes_file_t real_nt_query_attributes_file;
nt_query_attributes_file_t real_nt_query_full_attributes_file;

constexpr ULONG file_basic_information = 4;          // FILE_BASIC_INFORMATION, 40 bytes
constexpr ULONG file_network_open_information = 34;  // FILE_NETWORK_OPEN_INFORMATION, 56 bytes

NTSTATUS root_attributes(NTSTATUS status, POBJECT_ATTRIBUTES oa, PVOID information, ULONG type, ULONG size)
{
    if (status != status_access_denied || !nt_query_information_file || !information) return status;
    auto root = root_handle(oa);
    if (!root) root = ancestor_handle(oa);
    if (!root) return status;
    IO_STATUS_BLOCK iosb{};
    NTSTATUS const answered =
        nt_query_information_file(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(root)), &iosb, information, size, type);
    return answered >= 0 ? answered : status;
}

NTSTATUS NTAPI hook_nt_query_attributes_file(POBJECT_ATTRIBUTES oa, PVOID information)
{
    return root_attributes(real_nt_query_attributes_file(oa, information), oa, information, file_basic_information, 40);
}

NTSTATUS NTAPI hook_nt_query_full_attributes_file(POBJECT_ATTRIBUTES oa, PVOID information)
{
    return root_attributes(real_nt_query_full_attributes_file(oa, information), oa, information, file_network_open_information, 56);
}

NTSTATUS NTAPI hook_nt_create_named_pipe_file(PHANDLE handle, ULONG access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb,
    ULONG share, ULONG disposition, ULONG options, ULONG type, ULONG read_mode, ULONG completion, ULONG instances,
    ULONG in_quota, ULONG out_quota, PLARGE_INTEGER timeout)
{
    secured_attributes secured;
    oa = secured.apply(oa, false);
    if (oa && !oa->SecurityDescriptor && container_default_sd()) {
        secured.copy = *oa;
        secured.copy.SecurityDescriptor = container_default_sd();
        oa = &secured.copy;
    }
    NTSTATUS const status = real_nt_create_named_pipe_file(handle, access, oa, iosb, share, disposition, options, type, read_mode,
        completion, instances, in_quota, out_quota, timeout);
    std::wstring local;
    if (status == status_access_denied && local_pipe_name(oa, local))
        return with_name(oa, local, [&](POBJECT_ATTRIBUTES named) {
            return real_nt_create_named_pipe_file(handle, access, named, iosb, share, disposition, options, type, read_mode,
                completion, instances, in_quota, out_quota, timeout);
        });
    if (status == status_access_denied) log_denied(L"denied-pipe", oa, access, status);
    return status;
}

NTSTATUS NTAPI hook_nt_create_directory_object(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa)
{
    secured_attributes secured;
    oa = secured.apply(oa);
    NTSTATUS const status = real_nt_create_directory_object(handle, access, oa);
    std::wstring name;
    if (status == status_access_denied && container_object_name(oa, name)) {
        NTSTATUS retried = with_name(oa, name, [&](POBJECT_ATTRIBUTES named) { return real_nt_create_directory_object(handle, access, named); });
        // the global and the session's directory are one in the container: the second one opens the first
        if (retried == status_object_name_collision)
            retried = with_name(oa, name, [&](POBJECT_ATTRIBUTES named) { return real_nt_open_directory_object(handle, access, named); });
        return retried;
    }
    if (status == status_access_denied) log_denied(L"denied-directory", oa, access, status);
    return status;
}

NTSTATUS NTAPI hook_nt_create_directory_object_ex(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, HANDLE shadow, ULONG flags)
{
    NTSTATUS const status = real_nt_create_directory_object_ex(handle, access, oa, shadow, flags);
    std::wstring name;
    if (status == status_access_denied && container_object_name(oa, name))
        return with_name(oa, name, [&](POBJECT_ATTRIBUTES named) {
            return real_nt_create_directory_object_ex(handle, access, named, shadow, flags);
        });
    return status;
}

NTSTATUS NTAPI hook_nt_open_directory_object(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa)
{
    NTSTATUS const status = real_nt_open_directory_object(handle, access, oa);
    std::wstring name;
    if ((status == status_access_denied || status == status_object_name_not_found) && container_object_name(oa, name)) {
        NTSTATUS const retried = with_name(oa, name, [&](POBJECT_ATTRIBUTES named) { return real_nt_open_directory_object(handle, access, named); });
        if (retried >= 0) return retried;
    }
    if (status == status_access_denied) log_denied(L"denied-directory-open", oa, access, status);
    return status;
}

NTSTATUS NTAPI hook_nt_create_event(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, ULONG type, BOOLEAN state)
{
    secured_attributes secured;
    return real_nt_create_event(handle, access, secured.apply(oa), type, state);
}

NTSTATUS NTAPI hook_nt_create_mutant(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, BOOLEAN owner)
{
    secured_attributes secured;
    return real_nt_create_mutant(handle, access, secured.apply(oa), owner);
}

NTSTATUS NTAPI hook_nt_create_semaphore(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, LONG initial, LONG maximum)
{
    secured_attributes secured;
    return real_nt_create_semaphore(handle, access, secured.apply(oa), initial, maximum);
}

// A semaphore the container's namespace lacks, looked for in the session's: otok's jobserver, made outside the
// container (whose namespace exists only while a process of it does) and granted to it. The kernel opens it only if
// its DACL grants the container.
NTSTATUS NTAPI hook_nt_open_semaphore(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa)
{
    NTSTATUS const status = real_nt_open_semaphore(handle, access, oa);
    if (status != status_object_name_not_found || !oa) return status;
    auto name = name_of(oa);
    if (!oa->RootDirectory) {
        // \Sessions\<n>\AppContainerNamedObjects\<SID>\name
        if (container_objects.empty() || !starts_with_ci(name, container_objects + L"\\")) return status;
        name.remove_prefix(container_objects.size() + 1);
    }
    if (name.empty() || name.find(L'\\') != std::wstring_view::npos) return status;
    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    std::wstring const session_name = L"\\Sessions\\" + std::to_wstring(session) + L"\\BaseNamedObjects\\" + std::wstring(name);
    OBJECT_ATTRIBUTES absolute = *oa;
    absolute.RootDirectory = nullptr;
    NTSTATUS const retried = with_name(&absolute, session_name, [&](POBJECT_ATTRIBUTES named) { return real_nt_open_semaphore(handle, access, named); });
    return retried >= 0 ? retried : status;
}

NTSTATUS NTAPI hook_nt_create_section(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PLARGE_INTEGER size,
    ULONG protection, ULONG attributes, HANDLE file)
{
    secured_attributes secured;
    oa = secured.apply(oa);
    NTSTATUS const status = real_nt_create_section(handle, access, oa, size, protection, attributes, file);
    if (status == status_access_denied) log_denied(L"denied-section", oa, access, status);
    return status;
}

NTSTATUS NTAPI hook_nt_create_symbolic_link_object(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PUNICODE_STRING target)
{
    secured_attributes secured;
    oa = secured.apply(oa);
    NTSTATUS const status = real_nt_create_symbolic_link_object(handle, access, oa, target);
    if (status == status_access_denied) log_denied(L"denied-link", oa, access, status);
    return status;
}

// Cygwin sets its token's default DACL and its process's DACL to the user, Administrators and SYSTEM (uinfo.cc):
// objects it then makes without security, and its children, would shut the container out.
NTSTATUS NTAPI hook_nt_set_information_token(HANDLE token, TOKEN_INFORMATION_CLASS type, PVOID information, ULONG size)
{
    if (type == TokenDefaultDacl && information && static_cast<TOKEN_DEFAULT_DACL*>(information)->DefaultDacl) {
        SECURITY_DESCRIPTOR in;
        ::InitializeSecurityDescriptor(&in, SECURITY_DESCRIPTOR_REVISION);
        ::SetSecurityDescriptorDacl(&in, TRUE, static_cast<TOKEN_DEFAULT_DACL*>(information)->DefaultDacl, FALSE);
        widened_sd wide;
        if (wide.widen(&in)) {
            TOKEN_DEFAULT_DACL dacl{reinterpret_cast<PACL>(wide.acl.data())};
            return real_nt_set_information_token(token, type, &dacl, sizeof dacl);
        }
    }
    return real_nt_set_information_token(token, type, information, size);
}

NTSTATUS NTAPI hook_nt_set_security_object(HANDLE handle, SECURITY_INFORMATION what, PSECURITY_DESCRIPTOR sd)
{
    widened_sd wide;
    if ((what & DACL_SECURITY_INFORMATION) && sd && wide.widen(sd)) return real_nt_set_security_object(handle, what, &wide.sd);
    return real_nt_set_security_object(handle, what, sd);
}

// QueryDosDeviceW(NULL) lists \??, which an AppContainer may not enumerate, nor may it open the drive links: the drive
// letters and the table taken outside stand in (Cygwin's handle_to_fn needs them to name inherited handles).
DWORD WINAPI hook_query_dos_device_w(LPCWSTR name, LPWSTR buffer, DWORD size)
{
    DWORD const result = real_query_dos_device_w(name, buffer, size);
    DWORD const error = ::GetLastError();
    if (result || error != ERROR_ACCESS_DENIED) return result;
    if (!name) {
        DWORD const drives = ::GetLogicalDrives();
        DWORD n = 0;
        for (int i = 0; i < 26; ++i) {
            if (!(drives & (1u << i))) continue;
            if (n + 4 > size) {
                ::SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return 0;
            }
            buffer[n++] = static_cast<wchar_t>(L'A' + i);
            buffer[n++] = L':';
            buffer[n++] = 0;
        }
        buffer[n++] = 0;
        ::SetLastError(0);
        return n;
    }
    if (std::wcslen(name) == 2 && name[1] == L':') {
        wchar_t const letter = static_cast<wchar_t>(std::towupper(name[0]));
        if (letter >= L'A' && letter <= L'Z') {
            wchar_t const* device = the_payload.dos_devices[letter - L'A'];
            std::size_t const n = std::wcslen(device);
            if (n && n + 2 <= size) {
                std::wmemcpy(buffer, device, n);
                buffer[n] = 0;
                buffer[n + 1] = 0;
                ::SetLastError(0);
                return static_cast<DWORD>(n + 2);
            }
        }
    }
    ::SetLastError(error);
    return result;
}

using nt_set_information_process_t = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
nt_set_information_process_t real_nt_set_information_process;  // not hooked: what hook 14 calls

// --- children --------------------------------------------------------------------------------------------------------

// Duplicates `handle` into the child: its value there, 0 for none.
unsigned long long duplicate_into(HANDLE child, unsigned long long handle)
{
    HANDLE copy = nullptr;
    if (!handle || !::DuplicateHandle(::GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(handle)), child, &copy,
                       0, FALSE, DUPLICATE_SAME_ACCESS))
        return 0;
    return reinterpret_cast<ULONG_PTR>(copy);
}

// The device map of a new suspended child (hook 14): set here outside a container; in one, by otok's broker, to which
// the handle's value is sent.
void give_map(HANDLE child)
{
    if (the_payload.map_directory) {
        HANDLE directory = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(the_payload.map_directory));
        if (NTSTATUS const status = real_nt_set_information_process(child, 23 /* ProcessDeviceMap */, &directory, sizeof directory); status < 0)
            write_log(L"device-map", L"", status);
        return;
    }
    if (!the_payload.map_pipe[0]) return;
    unsigned long long request = reinterpret_cast<ULONG_PTR>(child);
    LONG reply = 0;
    DWORD got = 0;
    if (!::CallNamedPipeW(the_payload.map_pipe, &request, sizeof request, &reply, sizeof reply, &got, 10000) || got != sizeof reply)
        write_log(L"device-map-broker", L"", static_cast<NTSTATUS>(HRESULT_FROM_WIN32(::GetLastError())));
    else if (reply < 0)
        write_log(L"device-map", L"", reply);
}

// Gives a new suspended child its copy of the payload, then lets it run unless its creator wanted it suspended.
void after_create(DWORD flags, LPPROCESS_INFORMATION pi, wchar_t const* intended_environment)
{
    static payload copy;  // large: not on the stack of whatever thread starts processes
    static SRWLOCK lock = SRWLOCK_INIT;
    ::AcquireSRWLockExclusive(&lock);
    copy = the_payload;
    take_variables(copy, intended_environment);
    copy.null_device = duplicate_into(pi->hProcess, the_payload.null_device);
    copy.mountmgr = duplicate_into(pi->hProcess, the_payload.mountmgr);
    for (int i = 0; i < 26; ++i) copy.roots[i] = duplicate_into(pi->hProcess, the_payload.roots[i]);
    for (unsigned i = 0; i < the_payload.ancestor_count && i < max_ancestors; ++i)
        copy.ancestors[i].handle = duplicate_into(pi->hProcess, the_payload.ancestors[i].handle);
    copy.map_directory = duplicate_into(pi->hProcess, the_payload.map_directory);
    ::DetourCopyPayloadToProcess(pi->hProcess, payload_guid, &copy, sizeof copy);
    ::ReleaseSRWLockExclusive(&lock);
    give_map(pi->hProcess);
    if (!(flags & CREATE_SUSPENDED)) ::ResumeThread(pi->hThread);
}

// The children's ASLR as the first process's: no high entropy, so that DYNAMIC_BASE images land where they did in the
// parent (an AppContainer forces relocation; Cygwin's fork copies memory by the parent's addresses).
struct child_attributes
{
    std::vector<char> list;
    DWORD64 mitigation = PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_OFF;

    LPPROC_THREAD_ATTRIBUTE_LIST make()
    {
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        list.resize(size);
        auto const attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
        if (!::InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
            list.clear();
            return nullptr;
        }
        if (!::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigation, sizeof mitigation, nullptr, nullptr))
            return nullptr;
        return attributes;
    }

    ~child_attributes()
    {
        if (!list.empty()) ::DeleteProcThreadAttributeList(reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data()));
    }
};

template <class Char>
bool is_telemetry(Char const* application, Char const* command_line)
{
    Char const* const both[] = {application, command_line};
    for (Char const* s : both) {
        if (!s) continue;
        std::basic_string<Char> lower(s);
        for (auto& c : lower) c = static_cast<Char>(std::towlower(static_cast<wint_t>(c)));
        constexpr Char name[] = {'v', 'c', 't', 'i', 'p', '.', 'e', 'x', 'e', 0};
        if (lower.find(name) != std::basic_string<Char>::npos) return true;
    }
    return false;
}

// An environment block as CreateProcess takes it (UTF-16 with CREATE_UNICODE_ENVIRONMENT, else the ANSI code page;
// null: this process's), as UTF-16, ending with two nulls.
std::wstring intended_environment(LPVOID environment, DWORD flags)
{
    if (!environment) {
        wchar_t* const own = ::GetEnvironmentStringsW();
        std::wstring out = with_variable(own);
        ::FreeEnvironmentStringsW(own);
        return out;
    }
    if (flags & CREATE_UNICODE_ENVIRONMENT) return with_variable(static_cast<wchar_t const*>(environment));
    auto const ansi = static_cast<char const*>(environment);
    std::size_t length = 0;
    while (ansi[length] || ansi[length + 1]) ++length;
    length += 2;
    int const n = ::MultiByteToWideChar(CP_ACP, 0, ansi, static_cast<int>(length), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, ansi, static_cast<int>(length), out.data(), n);
    return out;
}

// A child of 32 bits, which this 64-bit DLL cannot be loaded into: it runs without the hooks (the device map is still set on
// it, but not on what it starts, which then sees no virtual drive). Noted in sandbox.log whatever came before, for the
// builder to tell (docs/PLAN.md decision 173). Detours' own way, a 32-bit rundll32 loading the DLL (DetourProcessViaHelper),
// is not taken: it needs a 32-bit build of the DLL, and without one it failed the start (no WINDIR in the environment) or
// let the child run unnoticed (rundll32 exits with 0 when it cannot load the DLL).
bool started_32_bit(HANDLE process)
{
    USHORT process_machine = IMAGE_FILE_MACHINE_UNKNOWN;
    USHORT native_machine = IMAGE_FILE_MACHINE_UNKNOWN;
    if (!::IsWow64Process2(process, &process_machine, &native_machine) || process_machine == IMAGE_FILE_MACHINE_UNKNOWN) return false;
    std::wstring image(32768, L'\0');
    DWORD size = static_cast<DWORD>(image.size());
    if (!::QueryFullProcessImageNameW(process, 0, image.data(), &size)) size = 0;
    image.resize(size);
    write_log(L"started-32-bit", image.empty() ? L"?" : image, 0, false);
    return true;
}

template <class StartupInfoEx, class StartupInfo, class Char, class Real>
BOOL create_process(Char const* application, Char* command_line, LPSECURITY_ATTRIBUTES process_attributes,
    LPSECURITY_ATTRIBUTES thread_attributes, BOOL inherit, DWORD flags, LPVOID environment, Char const* directory,
    StartupInfo* startup, LPPROCESS_INFORMATION pi, Real real)
{
    if (is_telemetry(application, command_line)) {
        ::SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    StartupInfoEx extended{};
    child_attributes attributes;
    DWORD extra = 0;
    if (!(flags & EXTENDED_STARTUPINFO_PRESENT) && startup)
        if (auto const list = attributes.make()) {
            std::memcpy(&extended.StartupInfo, startup, std::min<std::size_t>(startup->cb, sizeof extended.StartupInfo));
            extended.StartupInfo.cb = sizeof extended;
            extended.lpAttributeList = list;
            startup = &extended.StartupInfo;
            extra = EXTENDED_STARTUPINFO_PRESENT;
        }
    // the environment the creator means (its own when it gives none), as UTF-16; what the child is given has
    // LOCALAPPDATA, without which CreateProcess refuses a container process (the child's DLL removes it again)
    std::wstring const intended = intended_environment(environment, flags);
    std::wstring given = with_variable(intended.c_str(), L"LOCALAPPDATA", L"C:\\");
    // what DetourCreateProcessWithDllEx does, but for a 32-bit child (started_32_bit)
    if (!real(application, command_line, process_attributes, thread_attributes, inherit,
            flags | extra | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, given.data(), directory, startup, pi))
        return FALSE;
    LPCSTR dll = dll_path;
    if (!started_32_bit(pi->hProcess) && !::DetourUpdateProcessWithDll(pi->hProcess, &dll, 1)) {
        DWORD const error = ::GetLastError();
        ::TerminateProcess(pi->hProcess, ~0u);
        ::CloseHandle(pi->hProcess);
        ::CloseHandle(pi->hThread);
        ::SetLastError(error);
        return FALSE;
    }
    after_create(flags, pi, intended.c_str());
    return TRUE;
}

BOOL WINAPI hook_create_process_w(LPCWSTR application, LPWSTR command_line, LPSECURITY_ATTRIBUTES process_attributes,
    LPSECURITY_ATTRIBUTES thread_attributes, BOOL inherit, DWORD flags, LPVOID environment, LPCWSTR directory,
    LPSTARTUPINFOW startup, LPPROCESS_INFORMATION pi)
{
    return create_process<STARTUPINFOEXW>(application, command_line, process_attributes, thread_attributes, inherit, flags,
        environment, directory, startup, pi, real_create_process_w);
}

BOOL WINAPI hook_create_process_a(LPCSTR application, LPSTR command_line, LPSECURITY_ATTRIBUTES process_attributes,
    LPSECURITY_ATTRIBUTES thread_attributes, BOOL inherit, DWORD flags, LPVOID environment, LPCSTR directory,
    LPSTARTUPINFOA startup, LPPROCESS_INFORMATION pi)
{
    return create_process<STARTUPINFOEXA>(application, command_line, process_attributes, thread_attributes, inherit, flags,
        environment, directory, startup, pi, real_create_process_a);
}

// --- ALPC ------------------------------------------------------------------------------------------------------------

using nt_alpc_connect_port_t = NTSTATUS(NTAPI*)(PHANDLE, PUNICODE_STRING, POBJECT_ATTRIBUTES, PVOID, ULONG, PSID, PVOID, PULONG,
    PVOID, PVOID, PLARGE_INTEGER);
using nt_alpc_connect_port_ex_t = NTSTATUS(NTAPI*)(PHANDLE, POBJECT_ATTRIBUTES, POBJECT_ATTRIBUTES, PVOID, ULONG,
    PSECURITY_DESCRIPTOR, PVOID, PSIZE_T, PVOID, PVOID, PLARGE_INTEGER);

nt_alpc_connect_port_t real_nt_alpc_connect_port;
nt_alpc_connect_port_ex_t nt_alpc_connect_port_ex;

constexpr NTSTATUS status_server_sid_mismatch = static_cast<NTSTATUS>(0xC00002A0L);

// A client that asks its server to be the user (mspdb140.dll of `cl /Zi /FS` connecting to mspdbsrv): the kernel checks
// the server's token against a descriptor granting that SID, and a container's token passes only where its package SID
// is granted too, so a server in the container is never "the user". For a port of the container's own `RPC Control`,
// the requirement is asked again as the user in this container: a server of another user or container is refused as
// before, and ports outside the container's directory (LSA, the endpoint mapper) are never tried again
// (docs/tasks/windows-sandbox-mspdbsrv.md).
NTSTATUS NTAPI hook_nt_alpc_connect_port(PHANDLE port, PUNICODE_STRING name, POBJECT_ATTRIBUTES attributes, PVOID port_attributes,
    ULONG flags, PSID server, PVOID message, PULONG length, PVOID out_attributes, PVOID in_attributes, PLARGE_INTEGER timeout)
{
    ULONG const given = length ? *length : 0;
    NTSTATUS const status = real_nt_alpc_connect_port(port, name, attributes, port_attributes, flags, server, message, length,
        out_attributes, in_attributes, timeout);
    if (status != status_server_sid_mismatch || !nt_alpc_connect_port_ex || !server || container_objects.empty()
        || !the_payload.user_sid[0] || !the_payload.container_sid[0])
        return status;
    if (!starts_with_ci(view(name), container_objects + L"\\RPC Control\\") || view(name).size() <= container_objects.size() + 13)
        return status;
    PSID user = nullptr;
    if (!::ConvertStringSidToSidW(the_payload.user_sid, &user)) return status;
    bool const asks_user = ::EqualSid(server, user) != FALSE;
    ::LocalFree(user);
    if (!asks_user) return status;
    std::wstring const sddl = std::wstring(L"O:") + the_payload.user_sid + L"G:" + the_payload.user_sid + L"D:(A;;GA;;;"
        + the_payload.user_sid + L")(A;;GA;;;" + the_payload.container_sid + L")";
    PSECURITY_DESCRIPTOR required = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &required, nullptr)) return status;
    OBJECT_ATTRIBUTES connection;
    InitializeObjectAttributes(&connection, name, 0, nullptr, nullptr);
    SIZE_T size = given;
    NTSTATUS const retried = nt_alpc_connect_port_ex(port, &connection, attributes, port_attributes, flags, required, message,
        length ? &size : nullptr, out_attributes, in_attributes, timeout);
    if (length) *length = static_cast<ULONG>(size);
    ::LocalFree(required);
    return retried;
}

// --- virtual drives --------------------------------------------------------------------------------------------------

using get_final_path_name_by_handle_w_t = DWORD(WINAPI*)(HANDLE, LPWSTR, DWORD, DWORD);
get_final_path_name_by_handle_w_t real_get_final_path_name_by_handle_w;

// "\\?\C:\long\x" or "C:\long\x" under a virtual drive's directory as "\\?\Q:\x" / "Q:\x"; empty otherwise.
std::wstring through_drive(std::wstring_view path)
{
    std::wstring_view prefix;
    std::wstring_view rest = path;
    if (rest.starts_with(L"\\\\?\\")) {
        prefix = rest.substr(0, 4);
        rest.remove_prefix(4);
    }
    for (unsigned i = 0; i < the_payload.drive_count && i < max_drives; ++i) {
        std::wstring_view const real = the_payload.drives[i].real;
        if (real.empty() || !starts_with_ci(rest, real) || (rest.size() > real.size() && rest[real.size()] != L'\\')) continue;
        std::wstring out{prefix};
        out += the_payload.drives[i].letter;
        out += L":\\";
        std::wstring_view tail = rest.substr(real.size());
        if (!tail.empty()) tail.remove_prefix(1);
        out += tail;
        return out;
    }
    return {};
}

// Hook 15: a path as a DOS path through the virtual drive (the deepest directory first, as the payload orders them).
// The volume as a GUID or an NT device, and the path alone, are left as they are.
DWORD WINAPI hook_get_final_path_name_by_handle_w(HANDLE file, LPWSTR buffer, DWORD size, DWORD flags)
{
    if ((flags & (VOLUME_NAME_GUID | VOLUME_NAME_NT | VOLUME_NAME_NONE)) != 0 || !the_payload.drive_count)
        return real_get_final_path_name_by_handle_w(file, buffer, size, flags);
    std::wstring real(1024, L'\0');
    DWORD n = real_get_final_path_name_by_handle_w(file, real.data(), static_cast<DWORD>(real.size()), flags);
    if (n >= real.size()) {
        real.resize(n + 1);
        n = real_get_final_path_name_by_handle_w(file, real.data(), static_cast<DWORD>(real.size()), flags);
    }
    if (n == 0 || n >= real.size()) return real_get_final_path_name_by_handle_w(file, buffer, size, flags);
    real.resize(n);
    std::wstring const short_path = through_drive(real);
    std::wstring const& out = short_path.empty() ? real : short_path;
    if (out.size() + 1 > size) return static_cast<DWORD>(out.size() + 1);
    std::wmemcpy(buffer, out.c_str(), out.size() + 1);
    return static_cast<DWORD>(out.size());
}

// --- symbolic links on virtual drives --------------------------------------------------------------------------------

using create_symbolic_link_w_t = BOOLEAN(APIENTRY*)(LPCWSTR, LPCWSTR, DWORD);
using create_symbolic_link_a_t = BOOLEAN(APIENTRY*)(LPCSTR, LPCSTR, DWORD);
create_symbolic_link_w_t real_create_symbolic_link_w;  // kernelbase's; kernel32's is a jump into it (22631, 26300)
create_symbolic_link_a_t real_create_symbolic_link_a;  // kernel32's own

using rtl_dos_path_name_to_nt_path_name_t = NTSTATUS(NTAPI*)(PCWSTR, PUNICODE_STRING, PWSTR*, PVOID);
using rtl_determine_dos_path_name_type_t = ULONG(NTAPI*)(PCWSTR);
using rtl_free_unicode_string_t = VOID(NTAPI*)(PUNICODE_STRING);
constexpr ULONG rtl_path_type_relative = 5;  // "a\b", neither rooted nor on a drive
constexpr ULONG symlink_flag_relative = 1;

// SeCreateSymbolicLinkPrivilege enabled for this thread alone, as CreateSymbolicLinkW enables it for its request: a copy of
// the process's token impersonated, with the privilege on where the token holds it (an administrator's, disabled until
// asked). True when the thread impersonates now and must RevertToSelf; false for a thread already impersonating, left as
// it is, or a token without the privilege (developer mode lets NTFS make the link without it).
bool with_link_privilege()
{
    HANDLE token = nullptr;
    if (::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        ::CloseHandle(token);
        return false;
    }
    if (!::ImpersonateSelf(SecurityImpersonation)) return false;
    if (!::OpenThreadToken(::GetCurrentThread(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, TRUE, &token)) return true;
    TOKEN_PRIVILEGES privileges{1};
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (::LookupPrivilegeValueW(nullptr, SE_CREATE_SYMBOLIC_LINK_NAME, &privileges.Privileges[0].Luid))
        ::AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
    ::CloseHandle(token);
    return true;
}

using rtl_nt_status_to_dos_error_t = ULONG(NTAPI*)(NTSTATUS);

// The file or directory `name` made in the directory `parent` with the reparse point `data`, opened relative to the
// directory's handle: a thread impersonating finds \?? in its token's logon session, where the letters of otok's device
// map are not. Nothing is left on failure; the error is the last one.
bool set_link(HANDLE parent, std::wstring name, std::vector<unsigned char>& data, bool directory)
{
    HMODULE const ntdll = ::GetModuleHandleW(L"ntdll.dll");
    auto const create = reinterpret_cast<nt_create_file_t>(::GetProcAddress(ntdll, "NtCreateFile"));
    auto const to_error = reinterpret_cast<rtl_nt_status_to_dos_error_t>(::GetProcAddress(ntdll, "RtlNtStatusToDosError"));
    UNICODE_STRING leaf{static_cast<USHORT>(name.size() * sizeof(wchar_t)), static_cast<USHORT>(name.size() * sizeof(wchar_t)), name.data()};
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &leaf, OBJ_CASE_INSENSITIVE, parent, nullptr);
    IO_STATUS_BLOCK io{};
    HANDLE h = nullptr;
    NTSTATUS const status = create(&h, GENERIC_WRITE | DELETE | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL, 0, FILE_CREATE,
        FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT | (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE), nullptr, 0);
    if (status < 0) {
        ::SetLastError(to_error(status));
        return false;
    }
    DWORD got = 0;
    if (::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, data.data(), static_cast<DWORD>(data.size()), nullptr, 0, &got, nullptr)) {
        ::CloseHandle(h);
        return true;
    }
    DWORD const error = ::GetLastError();
    FILE_DISPOSITION_INFO remove{TRUE};
    ::SetFileInformationByHandle(h, FileDispositionInfo, &remove, sizeof remove);
    ::CloseHandle(h);
    ::SetLastError(error);
    return false;
}

// The link `link` to `target` made as CreateSymbolicLinkW makes it, with the file system's own request: a file (or a
// directory, with SYMBOLIC_LINK_FLAG_DIRECTORY) holding a symbolic link's reparse point, a relative target kept as given
// with the relative flag, another one as its NT path (substitute name) and as given (print name). On failure nothing is
// left and the error is the last one.
bool made_link(LPCWSTR link, LPCWSTR target, DWORD flags)
{
    HMODULE const ntdll = ::GetModuleHandleW(L"ntdll.dll");
    auto const to_nt = reinterpret_cast<rtl_dos_path_name_to_nt_path_name_t>(::GetProcAddress(ntdll, "RtlDosPathNameToNtPathName_U_WithStatus"));
    auto const type_of = reinterpret_cast<rtl_determine_dos_path_name_type_t>(::GetProcAddress(ntdll, "RtlDetermineDosPathNameType_U"));
    auto const free_string = reinterpret_cast<rtl_free_unicode_string_t>(::GetProcAddress(ntdll, "RtlFreeUnicodeString"));
    if (!to_nt || !type_of || !free_string || !*target) {
        ::SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    std::wstring const print{target};
    bool const relative = type_of(target) == rtl_path_type_relative;
    std::wstring substitute = print;
    if (!relative) {
        UNICODE_STRING nt{};
        if (to_nt(target, &nt, nullptr, nullptr) < 0) {
            ::SetLastError(ERROR_INVALID_NAME);
            return false;
        }
        substitute.assign(nt.Buffer, nt.Length / sizeof(wchar_t));
        free_string(&nt);
    }
    // REPARSE_DATA_BUFFER of a symbolic link: tag, data length, reserved; the names' offsets and lengths; flags; the names
    std::size_t const names = (substitute.size() + print.size()) * sizeof(wchar_t);
    if (20 + names > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) {
        ::SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    std::vector<unsigned char> data(20 + names);
    auto const put16 = [&](std::size_t at, std::size_t value) { *reinterpret_cast<USHORT*>(data.data() + at) = static_cast<USHORT>(value); };
    *reinterpret_cast<ULONG*>(data.data()) = IO_REPARSE_TAG_SYMLINK;
    put16(4, 12 + names);
    put16(8, 0);
    put16(10, substitute.size() * sizeof(wchar_t));
    put16(12, substitute.size() * sizeof(wchar_t));
    put16(14, print.size() * sizeof(wchar_t));
    *reinterpret_cast<ULONG*>(data.data() + 16) = relative ? symlink_flag_relative : 0;
    std::memcpy(data.data() + 20, substitute.data(), substitute.size() * sizeof(wchar_t));
    std::memcpy(data.data() + 20 + substitute.size() * sizeof(wchar_t), print.data(), print.size() * sizeof(wchar_t));

    // the directory holding the link opened as the process, through its device map; the link made in it with the privilege
    // enabled before it is opened, since NTFS checks the request against the security context of the open
    std::wstring full(32768, L'\0');
    DWORD const n = ::GetFullPathNameW(link, static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (n == 0 || n >= full.size()) return false;
    full.resize(n);
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    std::size_t const slash = full.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= full.size()) {
        ::SetLastError(ERROR_INVALID_NAME);
        return false;
    }
    std::wstring parent = full.substr(0, slash);
    if (parent.ends_with(L':') || parent.ends_with(L":\\")) parent = parent.substr(0, parent.find(L':') + 1) + L"\\";  // a root
    HANDLE const directory = ::CreateFileW(parent.c_str(), FILE_TRAVERSE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return false;
    bool const impersonating = with_link_privilege();
    bool const set = set_link(directory, full.substr(slash + 1), data, (flags & SYMBOLIC_LINK_FLAG_DIRECTORY) != 0);
    DWORD const error = ::GetLastError();
    if (impersonating) ::RevertToSelf();
    ::CloseHandle(directory);
    ::SetLastError(error);
    return set;
}

// Hook 20: CreateSymbolicLinkW of Windows 24H2 and newer (26100, 26300) fails with ERROR_PATH_NOT_FOUND for a link on a
// letter of otok's device map (with SeCreateSymbolicLinkPrivilege held but not enabled, ERROR_PRIVILEGE_NOT_HELD), where
// files and directories are made and a reparse point set by FSCTL_SET_REPARSE_POINT is accepted (docs/PLAN.md decision
// 143). It seems to open the link while impersonating, to enable the privilege, and an impersonating thread finds \?? in
// its token's logon session, without the process's map: a CreateFileW on the letter under ImpersonateSelf fails so on
// 22631 too, whose CreateSymbolicLinkW works. Refused so while the payload has virtual drives, the link is made with the
// file system's request relative to its directory opened as the process; a path really missing, or a user without the
// right to make links, fails there again: the kernel checks that right as for CreateSymbolicLinkW.
bool refused_on_drive(BOOLEAN made)
{
    DWORD const error = ::GetLastError();
    return !made && (error == ERROR_PATH_NOT_FOUND || error == ERROR_PRIVILEGE_NOT_HELD) && the_payload.drive_count;
}

BOOLEAN linked(create_symbolic_link_w_t real, LPCWSTR link, LPCWSTR target, DWORD flags)
{
    BOOLEAN const made = real(link, target, flags);
    if (!refused_on_drive(made) || !link || !target) return made;
    if (!made_link(link, target, flags)) return FALSE;
    ::SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOLEAN APIENTRY hook_create_symbolic_link_w(LPCWSTR link, LPCWSTR target, DWORD flags)
{
    return linked(real_create_symbolic_link_w, link, target, flags);
}

std::wstring widened_name(LPCSTR name);

BOOLEAN APIENTRY hook_create_symbolic_link_a(LPCSTR link, LPCSTR target, DWORD flags)
{
    BOOLEAN const made = real_create_symbolic_link_a(link, target, flags);
    if (!refused_on_drive(made) || !link || !target) return made;
    DWORD const refused = ::GetLastError();
    std::wstring const wide_link = widened_name(link), wide_target = widened_name(target);
    if (wide_link.empty() || wide_target.empty()) {
        ::SetLastError(refused);
        return FALSE;
    }
    if (!made_link(wide_link.c_str(), wide_target.c_str(), flags)) return FALSE;
    ::SetLastError(ERROR_SUCCESS);
    return TRUE;
}

// --- long names ------------------------------------------------------------------------------------------------------

using get_long_path_name_w_t = DWORD(WINAPI*)(LPCWSTR, LPWSTR, DWORD);
get_long_path_name_w_t real_get_long_path_name_w;  // kernelbase's (the api-ms-win sets)
get_long_path_name_w_t real_get_long_path_name_w_kernel32;  // kernel32 has its own, which LLVM imports

// Hook 16: GetLongPathNameW lists each ancestor in which a name could be a short one (S:\Developments for "Android"); the
// container may not list the ancestors of a toolchain outside the cache, and LLVM's programs, which expand their own
// path at the start, end with "Permission denied". Refused, a path with no '~' (a short name NTFS makes always has one)
// that the container can reach is its own long form and is given back as it is. Nothing is listed; a path with a '~'
// keeps the refusal.
DWORD kept_long_path(get_long_path_name_w_t real, LPCWSTR short_path, LPWSTR long_path, DWORD size)
{
    // the call may be in place (LLVM's is): the path is kept before the real one writes into the buffer
    std::wstring const path = short_path ? std::wstring{short_path} : std::wstring{};
    DWORD const n = real(short_path, long_path, size);
    if (n != 0 || ::GetLastError() != ERROR_ACCESS_DENIED || path.empty() || path.find(L'~') != std::wstring::npos) return n;
    if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        ::SetLastError(ERROR_ACCESS_DENIED);
        return 0;
    }
    if (path.size() + 1 > size) return static_cast<DWORD>(path.size() + 1);
    std::wmemcpy(long_path, path.c_str(), path.size() + 1);
    return static_cast<DWORD>(path.size());
}

DWORD WINAPI hook_get_long_path_name_w(LPCWSTR short_path, LPWSTR long_path, DWORD size)
{
    return kept_long_path(real_get_long_path_name_w, short_path, long_path, size);
}

DWORD WINAPI hook_get_long_path_name_w_kernel32(LPCWSTR short_path, LPWSTR long_path, DWORD size)
{
    return kept_long_path(real_get_long_path_name_w_kernel32, short_path, long_path, size);
}

// kernelbase's FindFirstFile entries reach the directory through an internal function, not through one another: on
// Windows 11 23H2 FindFirstFileA and FindFirstFileExA call the exported FindFirstFileExW but FindFirstFileW does not; on
// 24H2 and newer none does (docs/tasks/windows-sandbox-b2-24h2.md). Each export is hooked; where one still calls
// another, the inner hook answers and the outer one sees the search found. kernel32's are jumps into these.
using find_first_file_a_t = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using find_first_file_w_t = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using find_first_file_ex_a_t = HANDLE(WINAPI*)(LPCSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using find_first_file_ex_w_t = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using find_next_file_a_t = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
using find_next_file_w_t = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using find_close_t = BOOL(WINAPI*)(HANDLE);
find_first_file_a_t real_find_first_file_a;
find_first_file_w_t real_find_first_file_w;
find_first_file_ex_a_t real_find_first_file_ex_a;
find_first_file_ex_w_t real_find_first_file_ex_w;
find_next_file_a_t real_find_next_file_a;
find_next_file_w_t real_find_next_file_w;
find_close_t real_find_close;

// The searches hooks 17 and 18 answered: each an event of its own, a handle no other search has, with the entries
// FindNextFile still gives; closed by FindClose.
struct answered_search
{
    HANDLE handle;
    std::vector<WIN32_FIND_DATAW> rest;
};
SRWLOCK answered_lock = SRWLOCK_INIT;
std::vector<answered_search> answered_searches;

// A search answered with `entries` (the first written into `data`), or the refusal kept when there is none.
HANDLE answer_search(std::vector<WIN32_FIND_DATAW> entries, LPVOID data)
{
    HANDLE const search = entries.empty() ? nullptr : ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!search) {
        ::SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    *static_cast<WIN32_FIND_DATAW*>(data) = entries.front();
    entries.erase(entries.begin());
    ::AcquireSRWLockExclusive(&answered_lock);
    answered_searches.push_back({search, std::move(entries)});
    ::ReleaseSRWLockExclusive(&answered_lock);
    ::SetLastError(ERROR_SUCCESS);
    return search;
}

WIN32_FIND_DATAW find_data(std::wstring_view name, DWORD attributes, FILETIME created, FILETIME accessed, FILETIME written, DWORD size_high,
    DWORD size_low)
{
    WIN32_FIND_DATAW found{};
    found.dwFileAttributes = attributes;
    found.ftCreationTime = created;
    found.ftLastAccessTime = accessed;
    found.ftLastWriteTime = written;
    found.nFileSizeHigh = size_high;
    found.nFileSizeLow = size_low;
    std::wmemcpy(found.cFileName, name.data(), std::min<std::size_t>(name.size(), MAX_PATH - 1));
    return found;
}

// "X:\a\b", "X:/a/b/" as the payload names directories: "\??\X:\a\b"; the root "\??\X:\". Empty for another form.
std::wstring nt_directory(std::wstring_view dos)
{
    if (dos.size() < 3 || dos[1] != L':' || (dos[2] != L'\\' && dos[2] != L'/')) return {};
    std::wstring out = L"\\??\\";
    for (wchar_t const c : dos) out += c == L'/' ? L'\\' : c;
    while (out.size() > 7 && out.back() == L'\\') out.pop_back();
    return out;
}

// Hook 18: a listing ("dir\*", "dir\*.*") of a directory on the ways the payload names, refused, shows the next names on
// those ways alone, from their handles: b2 tells whether a file exists by listing each of its ancestors (filent.cpp), so
// the NDK's compiler was missing to it. What the container learns is what otok named to it.
HANDLE listed_way(std::wstring_view pattern, LPVOID data)
{
    std::size_t const slash = pattern.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) return INVALID_HANDLE_VALUE;
    std::wstring_view const mask = pattern.substr(slash + 1);
    if (mask != L"*" && mask != L"*.*") return INVALID_HANDLE_VALUE;
    std::wstring const directory = nt_directory(pattern.substr(0, slash + 1));
    if (directory.empty()) return INVALID_HANDLE_VALUE;
    std::vector<WIN32_FIND_DATAW> entries;
    for (unsigned i = 0; i < the_payload.ancestor_count && i < max_ancestors; ++i) {
        std::wstring_view const name = the_payload.ancestors[i].name;
        std::size_t const last = name.find_last_of(L'\\');
        if (last == std::wstring_view::npos || last + 1 >= name.size()) continue;  // a root, or no name
        // the parent of \??\X:\a is the root \??\X:\, with its backslash
        std::wstring_view const parent = name.substr(0, name[last - 1] == L':' ? last + 1 : last);
        if (!equals_ci(parent, directory)) continue;
        BY_HANDLE_FILE_INFORMATION information{};
        HANDLE const handle = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(the_payload.ancestors[i].handle));
        if (!::GetFileInformationByHandle(handle, &information)) continue;
        entries.push_back(find_data(name.substr(last + 1), information.dwFileAttributes, information.ftCreationTime,
            information.ftLastAccessTime, information.ftLastWriteTime, information.nFileSizeHigh, information.nFileSizeLow));
    }
    return answer_search(std::move(entries), data);
}

// Hook 17: FindFirstFile of one name, no wildcard in it, lists the directory holding it, which the container may not
// for the ancestors of a toolchain outside the cache: b2 finds the canonical name of each component of a path so (its
// pathnt.cpp). Refused, a name with no '~' whose attributes the container can read (a directory otok handed, or what is
// granted) is answered as the one entry found, its name as given; nothing beside it is told, and a name with another
// wildcard or a '~' keeps the refusal. Called once the real search was refused (ERROR_ACCESS_DENIED): the search
// answered, or INVALID_HANDLE_VALUE with the refusal.
HANDLE answered_find(std::wstring_view path, LPWIN32_FIND_DATAW data)
{
    std::size_t const slash = path.find_last_of(L"\\/");
    std::wstring_view const leaf = slash == std::wstring_view::npos ? path : path.substr(slash + 1);
    if (leaf == L"*" || leaf == L"*.*") {
        HANDLE const listed = listed_way(path, data);
        if (listed == INVALID_HANDLE_VALUE) ::SetLastError(ERROR_ACCESS_DENIED);
        return listed;
    }
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (leaf.empty() || leaf.size() >= MAX_PATH || leaf == L"." || leaf == L".." || path.find_first_of(L"*?<>\"~") != std::wstring_view::npos
        || !::GetFileAttributesExW(std::wstring{path}.c_str(), GetFileExInfoStandard, &a)) {
        ::SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    return answer_search({find_data(leaf, a.dwFileAttributes, a.ftCreationTime, a.ftLastAccessTime, a.ftLastWriteTime, a.nFileSizeHigh, a.nFileSizeLow)},
        data);
}

// Whether a search the real function gave is one hooks 17 and 18 may answer: refused, of names, with data as the
// standard level fills it (FindExInfoBasic leaves only the short name out, which these answers never give).
bool refused_search(HANDLE h, void const* name, void const* data, FINDEX_INFO_LEVELS level = FindExInfoStandard,
    FINDEX_SEARCH_OPS op = FindExSearchNameMatch)
{
    return h == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_ACCESS_DENIED && name && data && op == FindExSearchNameMatch
           && (level == FindExInfoStandard || level == FindExInfoBasic);
}

// The code page of the A functions' file names in this process (SetFileApisToOEM).
UINT file_code_page()
{
    return ::AreFileApisANSI() ? CP_ACP : CP_OEMCP;
}

// An entry of an answered search as the A functions give it; false when its name has no form in the code page.
bool narrow_find_data(WIN32_FIND_DATAW const& wide, LPWIN32_FIND_DATAA out)
{
    WIN32_FIND_DATAA a{};
    a.dwFileAttributes = wide.dwFileAttributes;
    a.ftCreationTime = wide.ftCreationTime;
    a.ftLastAccessTime = wide.ftLastAccessTime;
    a.ftLastWriteTime = wide.ftLastWriteTime;
    a.nFileSizeHigh = wide.nFileSizeHigh;
    a.nFileSizeLow = wide.nFileSizeLow;
    BOOL lossy = FALSE;
    UINT const page = file_code_page();
    bool const utf8 = page == CP_UTF8;  // which refuses the default-character arguments
    if (!::WideCharToMultiByte(page, 0, wide.cFileName, -1, a.cFileName, MAX_PATH, nullptr, utf8 ? nullptr : &lossy) || lossy) return false;
    *out = a;
    return true;
}

// A name the A functions were given, as UTF-16; empty when it cannot be read.
std::wstring widened_name(LPCSTR name)
{
    UINT const page = file_code_page();
    int const n = ::MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, name, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, name, -1, out.data(), n);
    out.pop_back();
    return out;
}

BOOL WINAPI hook_find_close(HANDLE search);

// The search answered for an A function: the first entry narrowed into `data`; an entry that cannot be narrowed keeps
// the refusal.
HANDLE answered_find_a(LPCSTR name, LPWIN32_FIND_DATAA data)
{
    std::wstring const path = widened_name(name);
    WIN32_FIND_DATAW wide{};
    HANDLE const search = path.empty() ? INVALID_HANDLE_VALUE : answered_find(path, &wide);
    if (search == INVALID_HANDLE_VALUE || narrow_find_data(wide, data)) return search;
    hook_find_close(search);
    ::SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
}

HANDLE WINAPI hook_find_first_file_ex_w(LPCWSTR name, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
{
    HANDLE const h = real_find_first_file_ex_w(name, level, data, op, filter, flags);
    return refused_search(h, name, data, level, op) ? answered_find(name, static_cast<LPWIN32_FIND_DATAW>(data)) : h;
}

HANDLE WINAPI hook_find_first_file_w(LPCWSTR name, LPWIN32_FIND_DATAW data)
{
    HANDLE const h = real_find_first_file_w(name, data);
    return refused_search(h, name, data) ? answered_find(name, data) : h;
}

HANDLE WINAPI hook_find_first_file_ex_a(LPCSTR name, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
{
    HANDLE const h = real_find_first_file_ex_a(name, level, data, op, filter, flags);
    return refused_search(h, name, data, level, op) ? answered_find_a(name, static_cast<LPWIN32_FIND_DATAA>(data)) : h;
}

HANDLE WINAPI hook_find_first_file_a(LPCSTR name, LPWIN32_FIND_DATAA data)
{
    HANDLE const h = real_find_first_file_a(name, data);
    return refused_search(h, name, data) ? answered_find_a(name, data) : h;
}

// The next entry of an answered search: 1 given, 0 none left, -1 not one of ours.
int next_answered(HANDLE search, WIN32_FIND_DATAW& data)
{
    ::AcquireSRWLockExclusive(&answered_lock);
    auto const at = std::ranges::find(answered_searches, search, &answered_search::handle);
    int const result = at == answered_searches.end() ? -1 : at->rest.empty() ? 0 : 1;
    if (result == 1) {
        data = at->rest.front();
        at->rest.erase(at->rest.begin());
    }
    ::ReleaseSRWLockExclusive(&answered_lock);
    if (result >= 0) ::SetLastError(result ? ERROR_SUCCESS : ERROR_NO_MORE_FILES);
    return result;
}

BOOL WINAPI hook_find_next_file_w(HANDLE search, LPWIN32_FIND_DATAW data)
{
    WIN32_FIND_DATAW next{};
    int const answered = next_answered(search, next);
    if (answered < 0) return real_find_next_file_w(search, data);
    if (answered) *data = next;
    return answered;
}

// kernelbase's FindNextFileA calls the exported FindNextFileW on 23H2 and 26300 alike; hooked too, so that an answered
// search never reaches the real function whatever a build of Windows does there. A name with no form in the code page
// ends the search.
BOOL WINAPI hook_find_next_file_a(HANDLE search, LPWIN32_FIND_DATAA data)
{
    WIN32_FIND_DATAW next{};
    int const answered = next_answered(search, next);
    if (answered < 0) return real_find_next_file_a(search, data);
    if (!answered) return FALSE;
    if (narrow_find_data(next, data)) return TRUE;
    ::SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

BOOL WINAPI hook_find_close(HANDLE search)
{
    ::AcquireSRWLockExclusive(&answered_lock);
    auto const at = std::ranges::find(answered_searches, search, &answered_search::handle);
    bool const ours = at != answered_searches.end();
    if (ours) answered_searches.erase(at);
    ::ReleaseSRWLockExclusive(&answered_lock);
    return ours ? ::CloseHandle(search) : real_find_close(search);
}

// --- start -----------------------------------------------------------------------------------------------------------

// The container's SID from the token, or from the payload where the token cannot be read (a forked Cygwin child).
void find_container()
{
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD size = 0;
        ::GetTokenInformation(token, TokenAppContainerSid, nullptr, 0, &size);
        container_sid_buffer.resize(size);
        if (size && ::GetTokenInformation(token, TokenAppContainerSid, container_sid_buffer.data(), size, &size))
            container_sid = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(container_sid_buffer.data())->TokenAppContainer;
        ::CloseHandle(token);
    }
    if (!container_sid && the_payload.container_sid[0]) {
        PSID sid = nullptr;
        if (::ConvertStringSidToSidW(the_payload.container_sid, &sid)) container_sid = sid;
    }
    container_objects = the_payload.container_objects;
    object_scope = the_payload.object_scope;
}

template <class T>
void attach(T& real, HMODULE module, char const* name, T hook)
{
    real = reinterpret_cast<T>(::GetProcAddress(module, name));
    if (real) ::DetourAttach(&reinterpret_cast<PVOID&>(real), reinterpret_cast<PVOID>(hook));
}

// Hook 20: kernelbase's CreateSymbolicLinkW and kernel32's own CreateSymbolicLinkA (where it calls the W one, the inner
// hook makes the link and the outer sees it made)
void attach_symbolic_links(HMODULE kernelbase)
{
    HMODULE const kernel32 = ::GetModuleHandleW(L"kernel32.dll");
    attach(real_create_symbolic_link_w, kernelbase, "CreateSymbolicLinkW", &hook_create_symbolic_link_w);
    attach(real_create_symbolic_link_a, kernel32, "CreateSymbolicLinkA", &hook_create_symbolic_link_a);
}

void install()
{
    HMODULE const ntdll = ::GetModuleHandleW(L"ntdll.dll");
    HMODULE const kernelbase = ::GetModuleHandleW(L"kernelbase.dll");
    real_nt_set_information_process = reinterpret_cast<nt_set_information_process_t>(::GetProcAddress(ntdll, "NtSetInformationProcess"));
    ::DetourTransactionBegin();
    ::DetourUpdateThread(::GetCurrentThread());
    attach(real_nt_create_file, ntdll, "NtCreateFile", &hook_nt_create_file);
    attach(real_nt_open_file, ntdll, "NtOpenFile", &hook_nt_open_file);
    nt_query_information_file = reinterpret_cast<nt_query_information_file_t>(::GetProcAddress(ntdll, "NtQueryInformationFile"));
    attach(real_nt_query_attributes_file, ntdll, "NtQueryAttributesFile", &hook_nt_query_attributes_file);
    attach(real_nt_query_full_attributes_file, ntdll, "NtQueryFullAttributesFile", &hook_nt_query_full_attributes_file);
    attach(real_nt_create_named_pipe_file, ntdll, "NtCreateNamedPipeFile", &hook_nt_create_named_pipe_file);
    attach(real_nt_create_directory_object, ntdll, "NtCreateDirectoryObject", &hook_nt_create_directory_object);
    attach(real_nt_create_directory_object_ex, ntdll, "NtCreateDirectoryObjectEx", &hook_nt_create_directory_object_ex);
    attach(real_nt_open_directory_object, ntdll, "NtOpenDirectoryObject", &hook_nt_open_directory_object);
    attach(real_nt_create_event, ntdll, "NtCreateEvent", &hook_nt_create_event);
    attach(real_nt_create_mutant, ntdll, "NtCreateMutant", &hook_nt_create_mutant);
    attach(real_nt_create_semaphore, ntdll, "NtCreateSemaphore", &hook_nt_create_semaphore);
    attach(real_nt_open_semaphore, ntdll, "NtOpenSemaphore", &hook_nt_open_semaphore);
    attach(real_nt_create_section, ntdll, "NtCreateSection", &hook_nt_create_section);
    attach(real_nt_create_symbolic_link_object, ntdll, "NtCreateSymbolicLinkObject", &hook_nt_create_symbolic_link_object);
    attach(real_nt_set_information_token, ntdll, "NtSetInformationToken", &hook_nt_set_information_token);
    attach(real_nt_set_security_object, ntdll, "NtSetSecurityObject", &hook_nt_set_security_object);
    nt_alpc_connect_port_ex = reinterpret_cast<nt_alpc_connect_port_ex_t>(::GetProcAddress(ntdll, "NtAlpcConnectPortEx"));
    attach(real_nt_alpc_connect_port, ntdll, "NtAlpcConnectPort", &hook_nt_alpc_connect_port);
    attach(real_query_dos_device_w, kernelbase, "QueryDosDeviceW", &hook_query_dos_device_w);
    attach(real_create_process_w, kernelbase, "CreateProcessW", &hook_create_process_w);
    attach(real_create_process_a, kernelbase, "CreateProcessA", &hook_create_process_a);
    attach(real_get_final_path_name_by_handle_w, kernelbase, "GetFinalPathNameByHandleW", &hook_get_final_path_name_by_handle_w);
    attach(real_get_long_path_name_w, kernelbase, "GetLongPathNameW", &hook_get_long_path_name_w);
    attach(real_get_long_path_name_w_kernel32, ::GetModuleHandleW(L"kernel32.dll"), "GetLongPathNameW", &hook_get_long_path_name_w_kernel32);
    attach(real_find_first_file_a, kernelbase, "FindFirstFileA", &hook_find_first_file_a);
    attach(real_find_first_file_w, kernelbase, "FindFirstFileW", &hook_find_first_file_w);
    attach(real_find_first_file_ex_a, kernelbase, "FindFirstFileExA", &hook_find_first_file_ex_a);
    attach(real_find_first_file_ex_w, kernelbase, "FindFirstFileExW", &hook_find_first_file_ex_w);
    attach(real_find_next_file_a, kernelbase, "FindNextFileA", &hook_find_next_file_a);
    attach(real_find_next_file_w, kernelbase, "FindNextFileW", &hook_find_next_file_w);
    attach(real_find_close, kernelbase, "FindClose", &hook_find_close);
    attach(real_set_unhandled_exception_filter, kernelbase, "SetUnhandledExceptionFilter", &hook_set_unhandled_exception_filter);
    attach_symbolic_links(kernelbase);
    ::DetourTransactionCommit();
}

// Hook 19: SkipFileAPIBrokering, bit 15 of the TEB's SameTebFlags (x64 offset 0x17EE, the bit kernelbase's CreateFileW and
// the other file functions test before brokering); per thread, so set in each as it starts.
void skip_file_brokering()
{
    auto* const flags = reinterpret_cast<USHORT*>(reinterpret_cast<unsigned char*>(::NtCurrentTeb()) + 0x17EE);
    *flags |= 0x8000;
}

bool in_container = false;

// Outside a container: the device map of the children and the paths through it (hooks 14 and 15), nothing else.
void install_drives_only()
{
    HMODULE const ntdll = ::GetModuleHandleW(L"ntdll.dll");
    HMODULE const kernelbase = ::GetModuleHandleW(L"kernelbase.dll");
    real_nt_set_information_process = reinterpret_cast<nt_set_information_process_t>(::GetProcAddress(ntdll, "NtSetInformationProcess"));
    ::DetourTransactionBegin();
    ::DetourUpdateThread(::GetCurrentThread());
    attach(real_create_process_w, kernelbase, "CreateProcessW", &hook_create_process_w);
    attach(real_create_process_a, kernelbase, "CreateProcessA", &hook_create_process_a);
    attach(real_get_final_path_name_by_handle_w, kernelbase, "GetFinalPathNameByHandleW", &hook_get_final_path_name_by_handle_w);
    attach(real_set_unhandled_exception_filter, kernelbase, "SetUnhandledExceptionFilter", &hook_set_unhandled_exception_filter);
    attach_symbolic_links(kernelbase);
    ::DetourTransactionCommit();
}

}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (::DetourIsHelperProcess()) return TRUE;
    if (reason == DLL_THREAD_ATTACH && in_container) skip_file_brokering();
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    ::DetourRestoreAfterWith();
    ::GetModuleFileNameA(self, dll_path, sizeof dll_path);
    DWORD size = 0;
    auto const found = static_cast<payload const*>(::DetourFindPayloadEx(payload_guid, &size));
    // Without its payload (a process started otherwise) the DLL does nothing.
    if (!found || size != sizeof(payload) || found->version != payload_version) return TRUE;
    the_payload = *found;
    // what CreateProcess rewrote for the container, back as the creator gave it, before the program reads it
    for (std::size_t i = 0; i < restored_count; ++i) {
        auto const& v = the_payload.variables[i];
        ::SetEnvironmentVariableW(restored_variables[i], v.present ? v.value : nullptr);
    }
    watch_exceptions();
    if (!the_payload.container_sid[0]) {
        install_drives_only();
        return TRUE;
    }
    find_container();
    install();
    in_container = true;
    skip_file_brokering();
    return TRUE;
}
