#include "shell.h"
#include "i18n.h"

#include <sddl.h>   /* ConvertSidToStringSidW */

/* CLSID of the Recycle Bin shell folder. */
#define RG_RECYCLE_CLSID L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}"

/* The shell folder is not re-entrant: SHQueryRecycleBin walking a huge bin
 * while SHEmptyRecycleBin (or SHFileOperation) deletes from it is a race
 * inside shell32.  Calls come from the poll thread and the operation thread,
 * so serialize them here rather than trusting the UI-level busy flag alone. */
static CRITICAL_SECTION g_shell_lock;
static INIT_ONCE        g_shell_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK shell_lock_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_shell_lock);
    return TRUE;
}

static void shell_lock(void)
{
    InitOnceExecuteOnce(&g_shell_once, shell_lock_init, NULL, NULL);
    EnterCriticalSection(&g_shell_lock);
}

static void shell_unlock(void)
{
    LeaveCriticalSection(&g_shell_lock);
}

/* Path helpers live further down with the delete path; the display count needs
 * them here. */
#define RG_BIN_PATH 1024

static BOOL path_join(wchar_t *out, size_t cap, const wchar_t *dir,
                      const wchar_t *name);
static BOOL long_path(wchar_t *out, size_t cap, wchar_t letter,
                      const wchar_t *tail);
static BOOL current_user_sid(wchar_t *out, size_t cap);

/* Recursive byte count of one $R payload.  Used only by the display count, so
 * a partial failure just means "ask the shell instead". */
static BOOL tree_bytes(const wchar_t *dir, long long *bytes)
{
    wchar_t pattern[RG_BIN_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (!path_join(pattern, RG_BIN_PATH, dir, L"*"))
        return FALSE;
    h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                         NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    do
    {
        wchar_t child[RG_BIN_PATH];

        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (!path_join(child, RG_BIN_PATH, dir, fd.cFileName))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                !tree_bytes(child, bytes))
            {
                FindClose(h);
                return FALSE;
            }
            continue;
        }
        *bytes += ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return TRUE;
}

/* What Explorer's own bin view counts: one item per $I record, size from the
 * $R payload beside it.  Reading two directory listings beats SHQueryRecycleBin,
 * which walks the whole bin through shell32 (100-800 ms on a big one) and is
 * why the card's 5 s poll used to hitch.  Only this user's SID folder is read;
 * anything unexpected returns FALSE and the shell stays the authority. */
static BOOL bin_count_fast(long long *count, long long *size)
{
    wchar_t me[RG_BIN_PATH];
    DWORD mask = GetLogicalDrives();
    BOOL seen = FALSE;
    int i;

    *count = 0;
    *size = 0;
    if (!current_user_sid(me, RG_BIN_PATH))
        return FALSE;

    for (i = 0; i < 26; i++)
    {
        wchar_t bin[RG_BIN_PATH], sid[RG_BIN_PATH], pat[RG_BIN_PATH];
        wchar_t drive[4];
        WIN32_FIND_DATAW fd;
        HANDLE h;

        if (!(mask & (1u << i)))
            continue;
        drive[0] = (wchar_t)(L'A' + i);
        drive[1] = L':';
        drive[2] = L'\\';
        drive[3] = 0;
        if (!long_path(bin, RG_BIN_PATH, drive[0], L"$Recycle.Bin"))
            continue;
        if (GetFileAttributesW(bin) == INVALID_FILE_ATTRIBUTES)
            continue;
        if (GetDriveTypeW(drive) != DRIVE_FIXED)
            return FALSE;    /* a volume we do not model: let the shell answer */
        if (!path_join(sid, RG_BIN_PATH, bin, me))
            continue;
        if (GetFileAttributesW(sid) == INVALID_FILE_ATTRIBUTES)
            continue;

        seen = TRUE;
        if (!path_join(pat, RG_BIN_PATH, sid, L"*"))
            return FALSE;
        h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch,
                             NULL, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE)
            return FALSE;
        do
        {
            wchar_t child[RG_BIN_PATH];

            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            if (!path_join(child, RG_BIN_PATH, sid, fd.cFileName))
                continue;
            if (wcsncmp(fd.cFileName, L"$I", 2) == 0 &&
                !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                (*count)++;
            else if (wcsncmp(fd.cFileName, L"$R", 2) == 0)
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                        !tree_bytes(child, size))
                    {
                        FindClose(h);
                        return FALSE;
                    }
                }
                else
                    *size += ((long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            }
            else if (wcsncmp(fd.cFileName, L"desktop.ini", 11) == 0)
                continue;   /* shell bookkeeping, not an item */
            else if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                continue;   /* some stray file: not an item, not a mystery */
            else
            {
                /* A directory that is neither record nor payload: a layout we
                 * do not model.  Let the shell answer. */
                FindClose(h);
                return FALSE;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return seen || *count == 0;
}

BOOL shell_query(long long *count, long long *size)
{
    SHQUERYRBINFO info;
    HRESULT hr;
    long long fast_c = 0, fast_s = 0;

    if (!count || !size)
        return FALSE;

    /* Fast path first.  An empty answer still goes through the shell: that is
     * the one case where being wrong is visible ("0 项" on a bin that is not),
     * and it is also the cheapest case to double-check. */
    shell_lock();
    if (bin_count_fast(&fast_c, &fast_s) && fast_c > 0)
    {
        shell_unlock();
        *count = fast_c;
        *size = fast_s;
        return TRUE;
    }

    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    hr = SHQueryRecycleBinW(NULL, &info);
    shell_unlock();

    if (FAILED(hr))
    {
        *count = 0;
        *size = 0;
        return FALSE;
    }
    *count = (long long)info.i64NumItems;
    *size  = (long long)info.i64Size;
    return TRUE;
}

/* ---------------------------------------------------------------- fast path
 *
 * SHEmptyRecycleBin() runs a shell transaction: every item is pushed through
 * COM, gets an undo record and costs a per-item round trip.  On a bin holding
 * thousands of small files that is 1-3 ms each - seconds of "nothing happens"
 * for what is really just "unlink everything under $Recycle.Bin".
 *
 * Deleting the payload ourselves reaches the same end state without the
 * bookkeeping.  It is taken only for fixed drives, only when the walk is fully
 * understood, and only when the result proves empty; anything unexpected (an
 * ACL we cannot touch, another user's bin folder, a removeable volume) drops
 * straight back to the shell call, so the worst case is today's behaviour. */

static BOOL path_join(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *name)
{
    size_t dl = wcslen(dir), nl = wcslen(name);

    if (dl + nl + 2 > cap)
        return FALSE;
    memcpy(out, dir, dl * sizeof(wchar_t));
    out[dl] = L'\\';
    memcpy(out + dl + 1, name, (nl + 1) * sizeof(wchar_t));
    return TRUE;
}

/* "\\\\?\\" prefix so a file at the bin's 260+ char depth still opens. */
static BOOL long_path(wchar_t *out, size_t cap, wchar_t letter, const wchar_t *tail)
{
    size_t n = 4;

    if (cap < n + 3 + wcslen(tail) + 1)
        return FALSE;
    memcpy(out, L"\\\\?\\", n * sizeof(wchar_t));
    out[n++] = letter;
    out[n++] = L':';
    out[n++] = L'\\';
    memcpy(out + n, tail, (wcslen(tail) + 1) * sizeof(wchar_t));
    return TRUE;
}

/* Bulk unlinks are latency-bound, not bandwidth-bound: waiting for each
 * DeleteFileW to round-trip through the filesystem filter stack leaves the
 * queue empty most of the time.  Four threads keep it fed (measured 1.6x over
 * a 20k-file bin; going wider only fights over the same directory lock).
 * The batch cap keeps memory flat no matter how many files the bin holds. */
#define RG_DEL_THREADS 4
#define RG_DEL_BATCH   256

/* Published while an empty runs so the card can count down instead of showing
 * a bare "正在清空… 12s" while nothing visible happens. */
static volatile LONG g_empty_done;

long long shell_empty_progress(void)
{
    return (long long)InterlockedCompareExchange(&g_empty_done, 0, 0);
}

typedef struct {
    wchar_t paths[RG_DEL_BATCH][RG_BIN_PATH];
    int      n;
    volatile LONG next, ok, fail;
} DelJob;

static DWORD WINAPI del_worker(void *arg)
{
    DelJob *j = (DelJob *)arg;
    LONG i;

    while ((i = InterlockedIncrement(&j->next) - 1) < j->n)
    {
        if (DeleteFileW(j->paths[i]))
            InterlockedIncrement(&j->ok);
        else
            InterlockedIncrement(&j->fail);
    }
    return 0;
}

/* Deletes whatever the batch holds and empties it.  The calling thread takes a
 * share too, which is also the whole job when thread creation fails. */
static void del_flush(DelJob *j, long long *deleted, long long *failed)
{
    HANDLE th[RG_DEL_THREADS];
    int started = 0, i;

    if (j->n <= 0)
        return;
    j->next = 0;
    j->ok = 0;
    j->fail = 0;

    if (j->n > 8)
    {
        for (i = 0; i < RG_DEL_THREADS; i++)
        {
            HANDLE t = CreateThread(NULL, 0, del_worker, j, 0, NULL);

            if (!t)
                break;
            th[started++] = t;
        }
    }
    del_worker(j);
    for (i = 0; i < started; i++)
    {
        WaitForSingleObject(th[i], INFINITE);
        CloseHandle(th[i]);
    }
    *deleted += j->ok;
    *failed += j->fail;
    if (j->ok)
        InterlockedExchangeAdd(&g_empty_done, j->ok);
    j->n = 0;
}

/* Walks one bin folder.  With a job it deletes as it goes and reports how many
 * entries went; without one it just counts what is there.  Reparse points are
 * unlinked, never followed, so a junction inside the bin cannot take us
 * outside it. */
static void tree_walk(const wchar_t *dir, DelJob *job, long long *hits, long long *failed)
{
    wchar_t pattern[RG_BIN_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (!path_join(pattern, RG_BIN_PATH, dir, L"*"))
    {
        (*failed)++;
        return;
    }
    h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                         NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
    {
        (*failed)++;
        return;
    }
    do
    {
        wchar_t child[RG_BIN_PATH];
        BOOL is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        BOOL is_link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (!path_join(child, RG_BIN_PATH, dir, fd.cFileName))
        {
            (*failed)++;
            continue;
        }

        if (!job)
        {
            (*hits)++;
            if (is_dir && !is_link)
                tree_walk(child, NULL, hits, failed);
            continue;
        }

        if (is_dir)
        {
            if (!is_link)
                tree_walk(child, job, hits, failed);
            /* Queued files must actually be gone before the folder holding
             * them can be removed - they are deleted in batches now, not as
             * the walk meets them. */
            if (job->n)
                del_flush(job, hits, failed);
            if (RemoveDirectoryW(child))
            {
                (*hits)++;
                InterlockedIncrement(&g_empty_done);
            }
            else
                (*failed)++;
            continue;
        }

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(child, fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
        if (job->n == RG_DEL_BATCH)
            del_flush(job, hits, failed);
        wcscpy(job->paths[job->n++], child);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

typedef struct {
    long long hit;          /* purged: entries removed.  counted: entries left. */
    long long failed;       /* entries we could not read or could not remove */
    BOOL      unsupported;  /* a bin we must not handle by hand */
} BinWalk;

/* The bin holds one folder per account that ever used this volume, and the
 * ones belonging to somebody else are simply not ours to empty - Explorer's
 * own bin view shows only the current user's, so only that folder is walked
 * and only its failures can send us back to the shell. */
static BOOL current_user_sid(wchar_t *out, size_t cap)
{
    HANDLE tok = NULL;
    TOKEN_USER *tu = NULL;
    DWORD len = 0;
    LPWSTR str = NULL;
    BOOL ok = FALSE;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return FALSE;
    GetTokenInformation(tok, TokenUser, NULL, 0, &len);
    if (len)
    {
        tu = (TOKEN_USER *)malloc(len);
        if (tu && GetTokenInformation(tok, TokenUser, tu, len, &len) &&
            ConvertSidToStringSidW(tu->User.Sid, &str) && str)
        {
            if (wcslen(str) + 1 <= cap)
            {
                wcscpy(out, str);
                ok = TRUE;
            }
            LocalFree(str);
        }
    }
    free(tu);
    CloseHandle(tok);
    return ok;
}

/* Every "$Recycle.Bin" on this machine, one SID folder at a time.  The folder
 * itself stays: Explorer recreates it, and on some volumes it carries ACLs we
 * would rather not retype. */
static void walk_bins(BinWalk *s, BOOL purge)
{
    wchar_t me[RG_BIN_PATH];
    DWORD mask = GetLogicalDrives();
    DelJob *job = purge ? (DelJob *)malloc(sizeof(DelJob)) : NULL;
    int i;

    /* No batch buffer (out of memory): walk it serially rather than give up. */
    if (job)
        job->n = 0;

    memset(s, 0, sizeof(*s));
    if (!current_user_sid(me, RG_BIN_PATH))
    {
        /* Without our own SID there is no way to tell whose bin is whose. */
        s->unsupported = TRUE;
        if (job)
            free(job);
        return;
    }

    for (i = 0; i < 26; i++)
    {
        wchar_t bin[RG_BIN_PATH], pat[RG_BIN_PATH];
        wchar_t drive[4];
        WIN32_FIND_DATAW fd;
        HANDLE h;

        if (!(mask & (1u << i)))
            continue;
        drive[0] = (wchar_t)(L'A' + i);
        drive[1] = L':';
        drive[2] = L'\\';
        drive[3] = 0;
        if (!long_path(bin, RG_BIN_PATH, drive[0], L"$Recycle.Bin"))
            continue;
        if (GetFileAttributesW(bin) == INVALID_FILE_ATTRIBUTES)
            continue;

        /* A volume we do not own the deletion path on is left to the shell. */
        if (GetDriveTypeW(drive) != DRIVE_FIXED)
        {
            s->unsupported = TRUE;
            continue;
        }

        if (!path_join(pat, RG_BIN_PATH, bin, L"*"))
            continue;
        h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch,
                             NULL, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE)
        {
            s->failed++;
            continue;
        }
        do
        {
            wchar_t sid[RG_BIN_PATH];

            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                /* A file sitting at the root of the bin means a layout we do
                 * not understand (pre-Vista volumes).  Leave it to the shell
                 * rather than report an empty bin that is not empty. */
                s->unsupported = TRUE;
                continue;
            }
            if (_wcsicmp(fd.cFileName, me) != 0)
                continue;   /* another account's bin: not ours to empty */
            if (!path_join(sid, RG_BIN_PATH, bin, fd.cFileName))
            {
                s->failed++;
                continue;
            }
            tree_walk(sid, job, &s->hit, &s->failed);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (job)
    {
        del_flush(job, &s->hit, &s->failed);
        free(job);
    }
}

BOOL shell_empty(BOOL confirm)
{
    DWORD flags = SHERB_NOPROGRESSUI | SHERB_NOSOUND;
    HRESULT hr;
    long long after = 1, size = 0;
    BinWalk walk;
    int i;

    if (!confirm)
        flags |= SHERB_NOCONFIRMATION;

    InterlockedExchange(&g_empty_done, 0);

    /* Fast path: no shell transaction, no undo records, no COM.  The walk is
     * serialized against the count poll for the same shell32 reason as every
     * other call here. */
    shell_lock();
    walk_bins(&walk, TRUE);
    shell_unlock();
    /* Nothing left to do: asking the shell to empty an already empty bin only
     * buys a transaction and a poll. */
    if (walk.hit == 0 && walk.failed == 0 && !walk.unsupported)
        return TRUE;
    if (walk.hit > 0 && walk.failed == 0 && !walk.unsupported)
    {
        /* Done when nothing is left.  A cheap re-walk answers that without
         * hammering the shell: 20 x 100 ms of SHQueryRecycleBin used to be
         * the tail of every empty, and it is pure latency on an empty bin. */
        for (i = 0; i < 6; i++)
        {
            BinWalk left;

            shell_lock();
            walk_bins(&left, FALSE);
            shell_unlock();
            if (left.hit == 0 && left.failed == 0 && !left.unsupported)
                return TRUE;
            Sleep(50);
        }
    }

    shell_lock();
    hr = SHEmptyRecycleBinW(NULL, NULL, flags);
    shell_unlock();
    if (FAILED(hr))
        return FALSE;

    /* Explorer can still be unlinking files when SHEmptyRecycleBin returns.
     * A single immediate count would report "failed" on a large bin even
     * though the operation is completing normally. */
    for (i = 0; i < 20; i++)
    {
        if (!shell_query(&after, &size))
            return FALSE;
        if (after == 0)
            break;
        Sleep(100);
    }
    return after == 0;
}

void shell_open_bin(void)
{
    ShellExecuteW(NULL, L"open", RG_RECYCLE_CLSID, NULL, NULL, SW_SHOWNORMAL);
}

BOOL shell_recycle_paths(wchar_t **paths, int n, wchar_t *message, size_t msgcap)
{
    wchar_t **existing = NULL;
    int n_existing = 0, i;
    size_t total = 0;
    wchar_t *joined = NULL, *p;
    SHFILEOPSTRUCTW op;
    int rc;
    int gone = 0;

    if (message && msgcap)
        message[0] = 0;

    existing = (wchar_t **)calloc((size_t)(n > 0 ? n : 1), sizeof(wchar_t *));
    if (!existing)
        return FALSE;

    for (i = 0; i < n; i++)
    {
        DWORD attr = GetFileAttributesW(paths[i]);
        if (attr != INVALID_FILE_ATTRIBUTES)
        {
            existing[n_existing++] = paths[i];
            total += wcslen(paths[i]) + 1;
        }
    }

    if (n_existing == 0)
    {
        free(existing);
        if (message)
            swprintf_s(message, msgcap, L"%ls", T(S_TOAST_NOTHING));
        return FALSE;
    }

    joined = (wchar_t *)calloc(total + 2, sizeof(wchar_t));
    if (!joined)
    {
        free(existing);
        return FALSE;
    }

    p = joined;
    for (i = 0; i < n_existing; i++)
    {
        size_t len = wcslen(existing[i]);
        memcpy(p, existing[i], len * sizeof(wchar_t));
        p += len;
        *p++ = L'\0'; /* double NUL terminates the list */
    }
    *p = L'\0';

    memset(&op, 0, sizeof(op));
    op.hwnd   = NULL;
    op.wFunc  = FO_DELETE;
    op.pFrom  = joined;
    op.pTo    = NULL;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    op.fAnyOperationsAborted = FALSE;

    shell_lock();
    rc = SHFileOperationW(&op);
    shell_unlock();

    if (rc == 0 && !op.fAnyOperationsAborted)
    {
        if (message)
            swprintf_s(message, msgcap, T(S_TOAST_RECYCLED), (long long)n_existing);
        free(joined);
        free(existing);
        return TRUE;
    }

    /* Fall back to "did the files disappear?" — SHFileOperation reports
     * failures for paths it silently skipped. */
    for (i = 0; i < n_existing; i++)
        if (GetFileAttributesW(existing[i]) == INVALID_FILE_ATTRIBUTES)
            gone++;

    if (gone == n_existing)
    {
        if (message)
            swprintf_s(message, msgcap, T(S_TOAST_RECYCLED), (long long)n_existing);
        free(joined);
        free(existing);
        return TRUE;
    }

    if (message)
    {
        long long left = (long long)(n_existing - gone);
        if (gone > 0)
            swprintf_s(message, msgcap, T(S_TOAST_PARTIAL), left);
        else
            swprintf_s(message, msgcap, L"%ls (code %d)", T(S_TOAST_FAILED), rc);
    }

    free(joined);
    free(existing);
    return FALSE;
}

void shell_format_size(long long n, wchar_t *out, size_t cap)
{
    static const wchar_t *units[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
    double v;
    int i;

    if (n <= 0)
    {
        swprintf_s(out, cap, L"0 B");
        return;
    }

    v = (double)n;
    for (i = 0; i < RG_COUNT(units); i++)
    {
        if (v < 1024.0 || i == RG_COUNT(units) - 1)
        {
            if (wcscmp(units[i], L"B") == 0)
                swprintf_s(out, cap, L"%lld %ls", (long long)v, units[i]);
            else
                swprintf_s(out, cap, L"%.2f %ls", v, units[i]);
            return;
        }
        v /= 1024.0;
    }
    swprintf_s(out, cap, L"%.2f TB", v);
}
