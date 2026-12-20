#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

typedef LONG(WINAPI *NtQueryInformationThreadFn)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef struct {
    PVOID Reserved1;
    PVOID TebBaseAddress;
    PVOID Reserved2[2];
    ULONG_PTR UniqueProcess;
    ULONG_PTR UniqueThread;
    PVOID Reserved3;
} THREAD_BASIC_INFORMATION_LOCAL;

static FILE *report;
static HANDLE process;
static DWORD pid;

/* ASan on Windows commits its shadow memory through handled access violations,
 * so first-chance exceptions are routine. Count them and keep the last few. */
enum { RECENT = 32 };
static struct {
    DWORD code, tid;
    DWORD64 address, op, target;
} recent[RECENT];
static unsigned long long first_chance;

static void note_first_chance(const EXCEPTION_RECORD *r, DWORD tid) {
    unsigned i = (unsigned)(first_chance++ % RECENT);
    recent[i].code = r->ExceptionCode;
    recent[i].tid = tid;
    recent[i].address = (DWORD64)(uintptr_t)r->ExceptionAddress;
    recent[i].op = r->NumberParameters >= 2 ? (DWORD64)r->ExceptionInformation[0] : 0;
    recent[i].target = r->NumberParameters >= 2 ? (DWORD64)r->ExceptionInformation[1] : 0;
}
static WCHAR prefix[MAX_PATH * 4];

static void path_for(WCHAR *out, size_t n, const WCHAR *suffix) {
    _snwprintf(out, n, L"%ls%ls", prefix, suffix);
    out[n - 1] = L'\0';
}

static void query_region(const char *label, DWORD64 address) {
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T got = VirtualQueryEx(process, (LPCVOID)(uintptr_t)address, &mbi, sizeof(mbi));
    if (!got) {
        fprintf(report, "%s address=0x%llx VirtualQueryEx=failed error=%lu\n", label,
                (unsigned long long)address, GetLastError());
        return;
    }
    fprintf(report,
            "%s address=0x%llx base=0x%llx size=0x%llx state=0x%lx protect=0x%lx type=0x%lx\n",
            label, (unsigned long long)address, (unsigned long long)(uintptr_t)mbi.BaseAddress,
            (unsigned long long)mbi.RegionSize, (unsigned long)mbi.State,
            (unsigned long)mbi.Protect, (unsigned long)mbi.Type);
}

static DWORD64 get_teb(HANDLE thread) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    NtQueryInformationThreadFn query =
        ntdll ? (NtQueryInformationThreadFn)(uintptr_t)GetProcAddress(ntdll,
                                                                      "NtQueryInformationThread")
              : NULL;
    THREAD_BASIC_INFORMATION_LOCAL tbi;
    if (!query || query(thread, 0, &tbi, sizeof(tbi), NULL) < 0)
        return 0;
    return (DWORD64)(uintptr_t)tbi.TebBaseAddress;
}

static void read_pointer(DWORD64 teb, DWORD offset, const char *name) {
    DWORD64 value = 0;
    SIZE_T got = 0;
    if (teb &&
        ReadProcessMemory(process, (LPCVOID)(uintptr_t)(teb + offset), &value, sizeof(value),
                          &got) &&
        got == sizeof(value))
        fprintf(report, "%s address=0x%llx value=0x%llx\n", name,
                (unsigned long long)(teb + offset), (unsigned long long)value);
    else
        fprintf(report, "%s address=unavailable\n", name);
}

static void registers(const CONTEXT *c) {
    fprintf(
        report,
        "registers RIP=0x%llx RSP=0x%llx RBP=0x%llx RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx\n",
        c->Rip, c->Rsp, c->Rbp, c->Rax, c->Rbx, c->Rcx, c->Rdx);
    fprintf(report,
            "registers RSI=0x%llx RDI=0x%llx R8=0x%llx R9=0x%llx R10=0x%llx R11=0x%llx R12=0x%llx "
            "R13=0x%llx R14=0x%llx R15=0x%llx EFLAGS=0x%lx\n",
            c->Rsi, c->Rdi, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15,
            c->EFlags);
    fprintf(report, "segments CS=%04x DS=%04x ES=%04x FS=%04x GS=%04x SS=%04x\n", c->SegCs,
            c->SegDs, c->SegEs, c->SegFs, c->SegGs, c->SegSs);
    fprintf(report,
            "debug-registers DR0=0x%llx DR1=0x%llx DR2=0x%llx DR3=0x%llx DR6=0x%llx DR7=0x%llx "
            "MXCSR=0x%lx\n",
            c->Dr0, c->Dr1, c->Dr2, c->Dr3, c->Dr6, c->Dr7, c->FltSave.MxCsr);
    fprintf(
        report,
        "x87-control CW=0x%x SW=0x%x TW=0x%x opcode=0x%x error-offset=0x%llx data-offset=0x%llx\n",
        c->FltSave.ControlWord, c->FltSave.StatusWord, c->FltSave.TagWord, c->FltSave.ErrorOpcode,
        (unsigned long long)c->FltSave.ErrorOffset, (unsigned long long)c->FltSave.DataOffset);
    for (unsigned i = 0; i < 8; ++i)
        fprintf(report, "x87[%u]=0x%016llx%016llx\n", i,
                (unsigned long long)c->FltSave.FloatRegisters[i].High,
                (unsigned long long)c->FltSave.FloatRegisters[i].Low);
    for (unsigned i = 0; i < 16; ++i)
        fprintf(report, "XMM%u=0x%016llx%016llx\n", i,
                (unsigned long long)c->FltSave.XmmRegisters[i].High,
                (unsigned long long)c->FltSave.XmmRegisters[i].Low);
}

static DWORD64 module_base(DWORD64 pc, const MODULEENTRY32W *mods, size_t n, const WCHAR **name) {
    for (size_t i = 0; i < n; ++i) {
        DWORD64 b = (DWORD64)(uintptr_t)mods[i].modBaseAddr;
        if (pc >= b && pc < b + mods[i].modBaseSize) {
            *name = mods[i].szModule;
            return b;
        }
    }
    *name = L"?";
    return 0;
}

static void capture_modules(MODULEENTRY32W *mods, size_t *count) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    *count = 0;
    if (snap == INVALID_HANDLE_VALUE) {
        fprintf(report, "modules unavailable error=%lu\n", GetLastError());
        return;
    }
    MODULEENTRY32W me = {.dwSize = sizeof(me)};
    if (Module32FirstW(snap, &me))
        do {
            if (*count < 512)
                mods[(*count)++] = me;
        } while ((me.dwSize = sizeof(me), Module32NextW(snap, &me)) != 0);
    fprintf(report, "modules count=%zu\n", *count);
    for (size_t i = 0; i < *count; ++i)
        fprintf(report, "module %ls base=0x%llx size=0x%lx path=%ls\n", mods[i].szModule,
                (unsigned long long)(uintptr_t)mods[i].modBaseAddr,
                (unsigned long)mods[i].modBaseSize, mods[i].szExePath);
    fflush(report);
    CloseHandle(snap);
}

static void thread_stack(DWORD tid, MODULEENTRY32W *mods, size_t mod_count, int faulting,
                         const CONTEXT *fault_context) {
    HANDLE thread = OpenThread(
        THREAD_QUERY_INFORMATION | THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, tid);
    if (!thread) {
        fprintf(report, "thread tid=%lu stack unavailable error=%lu\n", tid, GetLastError());
        return;
    }
    CONTEXT c;
    if (faulting && fault_context)
        c = *fault_context;
    else {
        ZeroMemory(&c, sizeof(c));
        c.ContextFlags = CONTEXT_FULL;
        if (!GetThreadContext(thread, &c)) {
            fprintf(report, "thread tid=%lu context unavailable error=%lu\n", tid, GetLastError());
            CloseHandle(thread);
            return;
        }
    }
    fprintf(report, "stack tid=%lu\n", tid);
    /* StackWalk64 keeps its position in sf, so sf is set up once. The first
     * call returns the starting frame itself. */
    STACKFRAME64 sf;
    ZeroMemory(&sf, sizeof(sf));
    sf.AddrPC.Offset = c.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrStack.Offset = c.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = c.Rbp;
    sf.AddrFrame.Mode = AddrModeFlat;
    for (unsigned i = 0; i < 128; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &sf, &c, NULL,
                         SymFunctionTableAccess64, SymGetModuleBase64, NULL))
            break;
        DWORD64 frame = sf.AddrPC.Offset;
        if (!frame)
            break;
        const WCHAR *name = NULL;
        DWORD64 base = module_base(frame, mods, mod_count, &name);
        fprintf(report, "  #%02u %ls+0x%llx (0x%llx)\n", i, name,
                (unsigned long long)(base ? frame - base : frame), (unsigned long long)frame);
    }
    CloseHandle(thread);
}

static void capture_exception(const EXCEPTION_DEBUG_INFO *info, DWORD tid) {
    DWORD code = info->ExceptionRecord.ExceptionCode;
    DWORD64 address = (DWORD64)(uintptr_t)info->ExceptionRecord.ExceptionAddress;
    DWORD64 target = 0;
    const char *access = "unknown";
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord.NumberParameters >= 2) {
        ULONG_PTR op = info->ExceptionRecord.ExceptionInformation[0];
        target = (DWORD64)info->ExceptionRecord.ExceptionInformation[1];
        access = op == 0 ? "read" : op == 1 ? "write" : op == 8 ? "execute" : "unknown";
    }
    WCHAR p[MAX_PATH * 4];
    path_for(p, sizeof(p) / sizeof(p[0]), L".txt");
    report = _wfopen(p, L"wb");
    if (!report)
        return;
    fprintf(
        report,
        "second-chance exception code=0x%08lx thread=%lu address=0x%llx access=%s target=0x%llx\n",
        (unsigned long)code, tid, (unsigned long long)address, access, (unsigned long long)target);
    if (code == EXCEPTION_ACCESS_VIOLATION)
        query_region("target", target);
    fprintf(report, "first-chance exceptions so far=%llu, most recent last:\n", first_chance);
    for (unsigned long long k = first_chance > RECENT ? first_chance - RECENT : 0; k < first_chance;
         ++k) {
        unsigned i = (unsigned)(k % RECENT);
        fprintf(report, "  code=0x%08lx thread=%lu address=0x%llx op=%llu target=0x%llx\n",
                (unsigned long)recent[i].code, recent[i].tid, (unsigned long long)recent[i].address,
                (unsigned long long)recent[i].op, (unsigned long long)recent[i].target);
    }

    HANDLE fault_thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_GET_CONTEXT, FALSE, tid);
    CONTEXT c;
    ZeroMemory(&c, sizeof(c));
    c.ContextFlags = CONTEXT_ALL;
    if (fault_thread && GetThreadContext(fault_thread, &c)) {
        registers(&c);
        query_region("RIP", c.Rip);
        DWORD64 teb = get_teb(fault_thread);
        fprintf(report, "TEB=0x%llx\n", (unsigned long long)teb);
        read_pointer(teb, 0x58, "TLS-pointer");
        fprintf(report, "TLS-slots-array address=0x%llx kind=inline\n",
                (unsigned long long)(teb + 0x1480));
        read_pointer(teb, 0x1480, "TLS-slots-first");
        read_pointer(teb, 0x1780, "TLS-expansion-slots");
        read_pointer(teb, 0x17c8, "FLS-data");
    } else
        fprintf(report, "faulting thread context unavailable error=%lu\n", GetLastError());
    MODULEENTRY32W *mods = (MODULEENTRY32W *)calloc(512, sizeof(*mods));
    size_t mod_count = 0;
    if (mods)
        capture_modules(mods, &mod_count);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(process, NULL, TRUE);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te = {.dwSize = sizeof(te)};
        if (Thread32First(snap, &te))
            do {
                if (te.th32OwnerProcessID == pid && mods)
                    thread_stack(te.th32ThreadID, mods, mod_count, te.th32ThreadID == tid, &c);
            } while ((te.dwSize = sizeof(te), Thread32Next(snap, &te)) != 0);
        CloseHandle(snap);
    }
    free(mods);
    if (fault_thread)
        CloseHandle(fault_thread);
    if (c.Rsp) {
        BYTE raw[512];
        SIZE_T got = 0;
        if (ReadProcessMemory(process, (LPCVOID)(uintptr_t)c.Rsp, raw, sizeof(raw), &got)) {
            fprintf(report, "raw-stack rsp=0x%llx bytes=%llu\n", (unsigned long long)c.Rsp,
                    (unsigned long long)got);
            for (SIZE_T i = 0; i < got; i += 16) {
                fprintf(report, "%08llx:", (unsigned long long)i);
                for (SIZE_T j = i; j < got && j < i + 16; ++j)
                    fprintf(report, " %02x", raw[j]);
                fputc('\n', report);
            }
        } else
            fprintf(report, "raw-stack unavailable error=%lu\n", GetLastError());
    }
    fflush(report);
    fclose(report);
    report = NULL;
    WCHAR dump[MAX_PATH * 4];
    path_for(dump, sizeof(dump) / sizeof(dump[0]), L".dmp");
    HANDLE file =
        CreateFileW(dump, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_TYPE flags =
            (MINIDUMP_TYPE)(MiniDumpWithDataSegs | MiniDumpWithThreadInfo | MiniDumpWithHandleData);
        if (!MiniDumpWriteDump(process, pid, file, flags, NULL, NULL, NULL))
            fprintf(stderr, "MiniDumpWriteDump failed: %lu\n", GetLastError());
        CloseHandle(file);
    } else
        fprintf(stderr, "dump create failed: %lu\n", GetLastError());
}

static WCHAR *quote_arg(const WCHAR *arg) {
    size_t len = wcslen(arg), cap = len * 2 + 3, pos = 0;
    WCHAR *out = (WCHAR *)calloc(cap, sizeof(WCHAR));
    if (!out)
        return NULL;
    out[pos++] = L'"';
    size_t slashes = 0;
    for (size_t i = 0; i < len; ++i) {
        if (arg[i] == L'\\') {
            ++slashes;
            continue;
        }
        if (arg[i] == L'"') {
            while (slashes--) {
                out[pos++] = L'\\';
                out[pos++] = L'\\';
            }
            slashes = 0;
            out[pos++] = L'\\';
            out[pos++] = L'"';
            continue;
        }
        while (slashes--) {
            out[pos++] = L'\\';
            out[pos++] = L'\\';
        }
        slashes = 0;
        out[pos++] = arg[i];
    }
    while (slashes--) {
        out[pos++] = L'\\';
        out[pos++] = L'\\';
    }
    out[pos++] = L'"';
    out[pos] = L'\0';
    return out;
}

int wmain(int argc, WCHAR **argv) {
    if (argc < 7 || wcscmp(argv[1], L"--timeout-ms") || wcscmp(argv[3], L"--prefix") ||
        wcscmp(argv[5], L"--")) {
        fwprintf(stderr, L"usage: windows-crash-capture.exe --timeout-ms MS --prefix FILE_PREFIX "
                         L"-- COMMAND [ARGS...]\n");
        return 2;
    }
    WCHAR *endptr = NULL;
    unsigned long timeout_ms = wcstoul(argv[2], &endptr, 10);
    if (!endptr || *endptr || !timeout_ms)
        return 2;
    wcsncpy(prefix, argv[4], sizeof(prefix) / sizeof(prefix[0]) - 1);
    WCHAR cmdline[32760] = L"";
    for (int i = 6; i < argc; ++i) {
        WCHAR *q = quote_arg(argv[i]);
        if (!q || wcslen(cmdline) + wcslen(q) + 2 >= sizeof(cmdline) / sizeof(cmdline[0])) {
            free(q);
            return 2;
        }
        if (i > 6)
            wcscat(cmdline, L" ");
        wcscat(cmdline, q);
        free(q);
    }
    SetEnvironmentVariableW(L"_NO_DEBUG_HEAP", L"1");
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        DEBUG_ONLY_THIS_PROCESS | CREATE_UNICODE_ENVIRONMENT, NULL, NULL, &si,
                        &pi)) {
        fwprintf(stderr, L"CreateProcessW failed: %lu for: %ls\n", GetLastError(), cmdline);
        return 2;
    }
    process = pi.hProcess;
    pid = pi.dwProcessId;
    int captured = 0;
    int initial_breakpoint = 0;
    ULONGLONG started = GetTickCount64();
    DWORD exit_code = 0;
    for (;;) {
        DEBUG_EVENT ev;
        ULONGLONG elapsed = GetTickCount64() - started;
        if (elapsed >= timeout_ms) {
            TerminateProcess(process, ERROR_TIMEOUT);
            for (;;) {
                DEBUG_EVENT dead;
                if (!WaitForDebugEvent(&dead, INFINITE))
                    break;
                if (dead.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
                    exit_code = dead.u.ExitProcess.dwExitCode;
                    ContinueDebugEvent(dead.dwProcessId, dead.dwThreadId, DBG_CONTINUE);
                    break;
                }
                if (dead.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT &&
                    dead.u.CreateProcessInfo.hFile)
                    CloseHandle(dead.u.CreateProcessInfo.hFile);
                if (dead.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && dead.u.LoadDll.hFile)
                    CloseHandle(dead.u.LoadDll.hFile);
                ContinueDebugEvent(dead.dwProcessId, dead.dwThreadId, DBG_CONTINUE);
            }
            WaitForSingleObject(process, INFINITE);
            GetExitCodeProcess(process, &exit_code);
            break;
        }
        DWORD wait_ms = (DWORD)(timeout_ms - elapsed);
        if (wait_ms > 1000)
            wait_ms = 1000;
        if (!WaitForDebugEvent(&ev, wait_ms)) {
            if (GetLastError() == ERROR_SEM_TIMEOUT)
                continue;
            break;
        }
        DWORD status = DBG_CONTINUE;
        switch (ev.dwDebugEventCode) {
        case EXCEPTION_DEBUG_EVENT:
            if (ev.u.Exception.dwFirstChance) {
                if (ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT &&
                    !initial_breakpoint) {
                    initial_breakpoint = 1;
                    status = DBG_CONTINUE;
                } else {
                    note_first_chance(&ev.u.Exception.ExceptionRecord, ev.dwThreadId);
                    status = DBG_EXCEPTION_NOT_HANDLED;
                }
            } else {
                if (!captured) {
                    capture_exception(&ev.u.Exception, ev.dwThreadId);
                    captured = 1;
                }
                status = DBG_EXCEPTION_NOT_HANDLED;
            }
            break;
        case CREATE_PROCESS_DEBUG_EVENT:
            CloseHandle(ev.u.CreateProcessInfo.hFile);
            break;
        case LOAD_DLL_DEBUG_EVENT:
            if (ev.u.LoadDll.hFile)
                CloseHandle(ev.u.LoadDll.hFile);
            break;
        case EXIT_PROCESS_DEBUG_EVENT:
            exit_code = ev.u.ExitProcess.dwExitCode;
            ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
            goto finished;
        default:
            break;
        }
        ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, status);
    }
finished:
    if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
        GetExitCodeProcess(process, &exit_code);
    WCHAR result[MAX_PATH * 4];
    path_for(result, sizeof(result) / sizeof(result[0]), L".exit");
    FILE *rf = _wfopen(result, L"wb");
    if (rf) {
        fprintf(rf, "%lu\n", (unsigned long)exit_code);
        fclose(rf);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
