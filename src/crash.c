/* Unhandled-exception reporter.
 *
 * The widget is a long-running tray app: if it dies, the user is left with a
 * vanished icon and nothing to report.  This writes one line plus a symbolised
 * call stack - and a minidump when dbghelp is around - to the same log the rest
 * of the app uses, so a crash can be diagnosed from the file instead of by
 * guessing at an offset.
 *
 * Cost when nothing crashes: one SetUnhandledExceptionFilter call at startup.
 */
#include "common.h"
#include <dbghelp.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

static wchar_t g_log[MAX_PATH];

static void log_path(void)
{
    wchar_t base[MAX_PATH];
    DWORD n;

    if (g_log[0])
        return;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        wcscpy(base, L".");
    {
        wchar_t dir[MAX_PATH];

        swprintf(dir, MAX_PATH, L"%ls\\%ls", base, RG_APP_NAME);
        CreateDirectoryW(dir, NULL);
        swprintf(g_log, MAX_PATH, L"%ls\\recycleglass.log", dir);
    }
}

static void put(const char *fmt, ...)
{
    FILE *f;
    va_list ap;

    log_path();
    /* Plain binary append: the "ccs=UTF-8" mode string is an MSVC extension that
     * minGW's _wfopen rejects, and a crash reporter that silently fails to open
     * its own log is worse than none.  Everything written here is ASCII. */
    f = _wfopen(g_log, L"ab");
    if (!f)
        return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void where(void *addr, char *out, size_t cap)
{
    HMODULE mod = NULL;
    char name[MAX_PATH] = "?";
    char *base = NULL;

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) && mod)
    {
        GetModuleFileNameA(mod, name, sizeof(name));
        base = strrchr(name, '\\');
        if (base)
            base++;
        else
            base = name;
        _snprintf(out, cap, "%s+0x%llx", base,
                  (unsigned long long)((size_t)addr - (size_t)mod));
    }
    else
        _snprintf(out, cap, "0x%p", addr);
    out[cap - 1] = 0;
}

static LONG CALLBACK on_crash(EXCEPTION_POINTERS *ep)
{
    CONTEXT ctx;
    STACKFRAME64 frame;
    HANDLE proc = GetCurrentProcess();
    HANDLE th = GetCurrentThread();
    char buf[512];
    DWORD machine;
    int i;

    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord)
        return EXCEPTION_EXECUTE_HANDLER;

    {
        void *addr = ep->ExceptionRecord->ExceptionAddress;

        where(addr, buf, sizeof(buf));
        put("=== CRASH: code=0x%08lx  at %s  rva=0x%llx",
            (unsigned long)ep->ExceptionRecord->ExceptionCode, buf,
            (unsigned long long)((char *)addr - (char *)GetModuleHandleW(NULL)));
        if (ep->ExceptionRecord->NumberParameters >= 2)
            put("=== access: %s address 0x%llx",
                ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    }

    /* A dump as well: the log answers "where", the dump answers "what was the
     * heap/register state" when that is not enough. */
    {
        wchar_t dump[MAX_PATH];
        HANDLE f;
        MINIDUMP_EXCEPTION_INFORMATION ei;

        wcscpy(dump, g_log);
        {
            wchar_t *slash = wcsrchr(dump, L'\\');

            if (slash)
                slash[1] = 0;
        }
        wcscat(dump, L"crash.dmp");
        f = CreateFileW(dump, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE)
        {
            memset(&ei, 0, sizeof(ei));
            ei.ThreadId = GetCurrentThreadId();
            ei.ExceptionPointers = ep;
            ei.ClientPointers = FALSE;
            if (MiniDumpWriteDump(proc, GetCurrentProcessId(), f, MiniDumpNormal,
                                  &ei, NULL, NULL))
                put("=== dump written next to this log");
            CloseHandle(f);
        }
    }

    if (!SymInitialize(proc, NULL, TRUE))
    {
        put("=== dbghelp unavailable (%lu); no stack", GetLastError());
        return EXCEPTION_EXECUTE_HANDLER;
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);

    memcpy(&ctx, ep->ContextRecord, sizeof(ctx));
    memset(&frame, 0, sizeof(frame));
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrStack.Mode = AddrModeFlat;
    frame.AddrFrame.Mode = AddrModeFlat;
#if defined(_M_X64) || defined(__x86_64__)
    machine = IMAGE_FILE_MACHINE_AMD64;
    frame.AddrPC.Offset = ctx.Rip;
    frame.AddrStack.Offset = ctx.Rsp;
    frame.AddrFrame.Offset = ctx.Rbp;
#else
    machine = IMAGE_FILE_MACHINE_I386;
    frame.AddrPC.Offset = ctx.Eip;
    frame.AddrStack.Offset = ctx.Esp;
    frame.AddrFrame.Offset = ctx.Ebp;
#endif

    for (i = 0; i < 24; i++)
    {
        DWORD64 disp = 0;
        char sym[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *si = (SYMBOL_INFO *)sym;
        IMAGEHLP_LINE64 ln;

        if (!StackWalk64(machine, proc, th, &frame, &ctx, NULL,
                         SymFunctionTableAccess64, SymGetModuleBase64, NULL))
            break;

        memset(sym, 0, sizeof(sym));
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 250;
        if (SymFromAddr(proc, frame.AddrPC.Offset, &disp, si))
        {
            memset(&ln, 0, sizeof(ln));
            ln.SizeOfStruct = sizeof(ln);
            if (SymGetLineFromAddr64(proc, frame.AddrPC.Offset, (DWORD *)&disp, &ln))
                put("  #%02d %s+0x%llx  (%s:%lu)", i, si->Name,
                    (unsigned long long)disp, ln.FileName, ln.LineNumber);
            else
                put("  #%02d %s+0x%llx", i, si->Name, (unsigned long long)disp);
        }
        else
        {
            where((void *)(size_t)frame.AddrPC.Offset, buf, sizeof(buf));
            put("  #%02d %s", i, buf);
        }
    }
    SymCleanup(proc);
    return EXCEPTION_EXECUTE_HANDLER;
}

void crash_install(void)
{
    HANDLE probe;

    log_path();
    probe = CreateFileW(g_log, FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (probe != INVALID_HANDLE_VALUE)
        CloseHandle(probe);
    put("--- crash handler armed (%ls)", g_log);
    SetUnhandledExceptionFilter(on_crash);
}
