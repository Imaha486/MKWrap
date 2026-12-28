/* Windows Installer (.msi) をインストールせずに展開する
 * msi.dll のデータベース読み取り (Directory / Component / File / Media 表) だけを使い、
 * 圧縮されたファイルは CAB (外部ファイル、または MSI に埋め込まれたもの) から setupapi で取り出す。
 * msiexec もインストーラのスクリプトも動かさないので、レジストリ・スタートメニュー・アンインストール情報は一切変わらない。 */
#include "common.h"
#include <msi.h>
#include <msiquery.h>
#include <setupapi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct { wchar_t key[80], parent[80], target[MAX_PATH], source[MAX_PATH]; int done; wchar_t path[MAX_PATH * 2], spath[MAX_PATH * 2]; } mdir_t;
typedef struct { wchar_t key[80], dir[80]; } mcomp_t;
typedef struct { wchar_t key[80], comp[80], name[MAX_PATH], sname[MAX_PATH]; int seq, attr, done; wchar_t out[MAX_PATH * 2]; } mfile_t;

static mdir_t *g_d; static int g_nd;
static mcomp_t *g_c; static int g_nc;
static mfile_t *g_f; static int g_nf;
static int g_count;

static void rec_str(MSIHANDLE rec, UINT field, wchar_t *out, DWORD n)
{
    DWORD len = n;
    out[0] = 0;
    if (MsiRecordGetStringW(rec, field, out, &len) != ERROR_SUCCESS) out[0] = 0;
}
/* "短い名前|長い名前" → 長い名前 */
static void long_name(const wchar_t *in, wchar_t *out, int n)
{
    const wchar_t *b = wcschr(in, L'|');
    lstrcpynW(out, b ? b + 1 : in, n);
}
/* DefaultDir "対象[:元]" を分ける */
static void split_defdir(const wchar_t *in, wchar_t *target, wchar_t *source)
{
    wchar_t t[MAX_PATH], *c;
    lstrcpynW(t, in, MAX_PATH);
    c = wcschr(t, L':');
    if (c) { *c = 0; long_name(c + 1, source, MAX_PATH); } else source[0] = 0;
    long_name(t, target, MAX_PATH);
    if (!source[0]) wcscpy(source, target);
}
static mdir_t *find_dir(const wchar_t *k) { int i; for (i = 0; i < g_nd; i++) if (!wcscmp(g_d[i].key, k)) return &g_d[i]; return NULL; }
static mcomp_t *find_comp(const wchar_t *k) { int i; for (i = 0; i < g_nc; i++) if (!wcscmp(g_c[i].key, k)) return &g_c[i]; return NULL; }
static mfile_t *find_file(const wchar_t *k) { int i; for (i = 0; i < g_nf; i++) if (!wcscmp(g_f[i].key, k)) return &g_f[i]; return NULL; }

/* フォルダの相対パス (TARGETDIR からの。"." は親と同じ) を求める */
static void resolve(mdir_t *d, int depth)
{
    mdir_t *p;
    if (d->done || depth > 64) return;
    d->done = 1;
    p = d->parent[0] && wcscmp(d->parent, d->key) ? find_dir(d->parent) : NULL;
    if (p) { resolve(p, depth + 1); wcscpy(d->path, p->path); wcscpy(d->spath, p->spath); }
    else { d->path[0] = 0; d->spath[0] = 0; return; }   /* TARGETDIR (根) */
    if (wcscmp(d->target, L".") && d->target[0]) {
        if (d->path[0]) wcscat(d->path, L"\\");
        wcscat(d->path, d->target);
    }
    if (wcscmp(d->source, L".") && d->source[0]) {
        if (d->spath[0]) wcscat(d->spath, L"\\");
        wcscat(d->spath, d->source);
    }
}

static int load_tables(MSIHANDLE db)
{
    MSIHANDLE v, r; wchar_t tmp[MAX_PATH];
    /* Directory */
    if (MsiDatabaseOpenViewW(db, L"SELECT `Directory`, `Directory_Parent`, `DefaultDir` FROM `Directory`", &v) != ERROR_SUCCESS) return 0;
    MsiViewExecute(v, 0);
    while (MsiViewFetch(v, &r) == ERROR_SUCCESS) {
        mdir_t *d;
        g_d = (mdir_t *)realloc(g_d, (g_nd + 1) * sizeof *g_d); d = &g_d[g_nd++]; memset(d, 0, sizeof *d);
        rec_str(r, 1, d->key, 80); rec_str(r, 2, d->parent, 80); rec_str(r, 3, tmp, MAX_PATH);
        split_defdir(tmp, d->target, d->source);
        MsiCloseHandle(r);
    }
    MsiCloseHandle(v);
    /* Component */
    if (MsiDatabaseOpenViewW(db, L"SELECT `Component`, `Directory_` FROM `Component`", &v) != ERROR_SUCCESS) return 0;
    MsiViewExecute(v, 0);
    while (MsiViewFetch(v, &r) == ERROR_SUCCESS) {
        mcomp_t *c;
        g_c = (mcomp_t *)realloc(g_c, (g_nc + 1) * sizeof *g_c); c = &g_c[g_nc++]; memset(c, 0, sizeof *c);
        rec_str(r, 1, c->key, 80); rec_str(r, 2, c->dir, 80);
        MsiCloseHandle(r);
    }
    MsiCloseHandle(v);
    /* File */
    if (MsiDatabaseOpenViewW(db, L"SELECT `File`, `Component_`, `FileName`, `Sequence`, `Attributes` FROM `File`", &v) != ERROR_SUCCESS) return 0;
    MsiViewExecute(v, 0);
    while (MsiViewFetch(v, &r) == ERROR_SUCCESS) {
        mfile_t *f; wchar_t fn[MAX_PATH], *c;
        g_f = (mfile_t *)realloc(g_f, (g_nf + 1) * sizeof *g_f); f = &g_f[g_nf++]; memset(f, 0, sizeof *f);
        rec_str(r, 1, f->key, 80); rec_str(r, 2, f->comp, 80); rec_str(r, 3, fn, MAX_PATH);
        c = wcschr(fn, L'|');
        long_name(fn, f->name, MAX_PATH);
        if (c) { *c = 0; wcscpy(f->sname, fn); } else wcscpy(f->sname, f->name);
        f->seq = MsiRecordGetInteger(r, 4); f->attr = MsiRecordGetInteger(r, 5);
        MsiCloseHandle(r);
    }
    MsiCloseHandle(v);
    return g_nf > 0;
}

/* 展開先のパスを決める。全ファイルに共通する先頭のフォルダ (Program Files\メーカー\製品 など) は省く */
static void make_outputs(const wchar_t *dst)
{
    int i, j; wchar_t common[MAX_PATH * 2] = L""; int have = 0;
    for (i = 0; i < g_nd; i++) resolve(&g_d[i], 0);
    for (i = 0; i < g_nf; i++) {
        mcomp_t *c = find_comp(g_f[i].comp); mdir_t *d = c ? find_dir(c->dir) : NULL;
        const wchar_t *dp = d ? d->path : L"";
        if (!have) { wcscpy(common, dp); have = 1; }
        else {   /* フォルダ単位で共通部分を縮める */
            for (j = 0; common[j] && towlower(common[j]) == towlower(dp[j]); j++) {}
            if (common[j] || (dp[j] && dp[j] != L'\\')) {
                while (j > 0 && common[j] != L'\\') j--;
                common[j] = 0;
            }
        }
    }
    for (i = 0; i < g_nf; i++) {
        mcomp_t *c = find_comp(g_f[i].comp); mdir_t *d = c ? find_dir(c->dir) : NULL;
        const wchar_t *dp = d ? d->path : L""; size_t cl = wcslen(common);
        wchar_t rel[MAX_PATH * 2];
        dp += cl; while (*dp == L'\\') dp++;
        if (*dp) _snwprintf(rel, MAX_PATH * 2, L"%ls\\%ls", dp, g_f[i].name); else lstrcpynW(rel, g_f[i].name, MAX_PATH * 2);
        mk_sanitize_rel(rel);
        mk_path_join(g_f[i].out, MAX_PATH * 2, dst, rel);
    }
    if (common[0]) mk_log(L"  共通のフォルダ「%ls」は省いて展開します\r\n", common);
}

static UINT CALLBACK cab_cb(PVOID ctx, UINT msg, UINT_PTR p1, UINT_PTR p2)
{
    (void)ctx; (void)p2;
    if (msg == SPFILENOTIFY_FILEINCABINET) {
        FILE_IN_CABINET_INFO_W *fi = (FILE_IN_CABINET_INFO_W *)p1;
        mfile_t *f = find_file(fi->NameInCabinet);
        if (!f || f->done) return FILEOP_SKIP;
        mk_mkdirs_for_file(f->out);
        lstrcpynW(fi->FullTargetName, f->out, MAX_PATH);
        f->done = 1;
        return FILEOP_DOIT;
    }
    if (msg == SPFILENOTIFY_FILEEXTRACTED) {
        FILEPATHS_W *fp = (FILEPATHS_W *)p1;
        if (fp->Win32Error == NO_ERROR) { g_count++; mk_log(L"  %ls\r\n", fp->Target); }
        else mk_log(L"  展開失敗 (%lu): %ls\r\n", (unsigned long)fp->Win32Error, fp->Target);
        return NO_ERROR;
    }
    if (msg == SPFILENOTIFY_NEEDNEWCABINET) return ERROR_FILE_NOT_FOUND;
    return NO_ERROR;
}

/* MSI に埋め込まれた CAB (#名前) を一時ファイルに書き出す */
static int dump_stream(MSIHANDLE db, const wchar_t *name, const wchar_t *out)
{
    MSIHANDLE v, r; wchar_t q[256]; char buf[65536]; DWORD n; HANDLE h; int ok = 0;
    _snwprintf(q, 256, L"SELECT `Data` FROM `_Streams` WHERE `Name` = '%ls'", name);
    if (MsiDatabaseOpenViewW(db, q, &v) != ERROR_SUCCESS) return 0;
    MsiViewExecute(v, 0);
    if (MsiViewFetch(v, &r) == ERROR_SUCCESS) {
        h = CreateFileW(out, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD w;
            for (;;) { n = sizeof buf; if (MsiRecordReadStream(r, 1, buf, &n) != ERROR_SUCCESS || !n) break; WriteFile(h, buf, n, &w, NULL); ok = 1; }
            CloseHandle(h);
        }
        MsiCloseHandle(r);
    }
    MsiCloseHandle(v);
    return ok;
}

/* 戻り値: 展開したファイル数 (0 以下は失敗) */
int msi_extract_direct(const wchar_t *msi, const wchar_t *srcdir, const wchar_t *dst)
{
    MSIHANDLE db = 0, v, r; int i, ncab = 0, nmiss = 0;
    g_nd = g_nc = g_nf = 0; g_count = 0;
    if (MsiOpenDatabaseW(msi, MSIDBOPEN_READONLY, &db) != ERROR_SUCCESS) { mk_log(L"MSI のデータベースを開けません: %ls\r\n", msi); return -1; }
    if (!load_tables(db)) { mk_log(L"MSI のファイル表を読めません\r\n"); MsiCloseHandle(db); return -1; }
    make_outputs(dst);
    /* CAB に入ったファイル */
    if (MsiDatabaseOpenViewW(db, L"SELECT `DiskId`, `LastSequence`, `Cabinet` FROM `Media`", &v) == ERROR_SUCCESS) {
        MsiViewExecute(v, 0);
        while (MsiViewFetch(v, &r) == ERROR_SUCCESS) {
            wchar_t cab[MAX_PATH], path[MAX_PATH * 2];
            rec_str(r, 3, cab, MAX_PATH);
            MsiCloseHandle(r);
            if (!cab[0]) continue;
            if (cab[0] == L'#') {
                wchar_t tmpdir[MAX_PATH];
                GetTempPathW(MAX_PATH, tmpdir);
                _snwprintf(path, MAX_PATH * 2, L"%lsmkx_%lu.cab", tmpdir, (unsigned long)GetCurrentProcessId());
                if (!dump_stream(db, cab + 1, path)) { mk_log(L"埋め込みの CAB %ls を取り出せません\r\n", cab + 1); continue; }
                mk_log(L"[CAB (MSI に埋め込み)] %ls\r\n", cab + 1);
                if (!SetupIterateCabinetW(path, 0, cab_cb, NULL)) mk_log(L"CAB を展開できません (%lu)\r\n", GetLastError());
                DeleteFileW(path);
            } else {
                mk_path_join(path, MAX_PATH * 2, srcdir, cab);
                if (!mk_file_exists(path)) { mk_log(L"CAB が見つかりません: %ls\r\n", path); continue; }
                mk_log(L"[CAB] %ls\r\n", path);
                if (!SetupIterateCabinetW(path, 0, cab_cb, NULL)) mk_log(L"CAB を展開できません (%lu)\r\n", GetLastError());
            }
            ncab++;
        }
        MsiCloseHandle(v);
    }
    /* CAB に入っていない (非圧縮で CD に置かれた) ファイル */
    for (i = 0; i < g_nf; i++) {
        mcomp_t *c; mdir_t *d; wchar_t sp[MAX_PATH * 2], rel[MAX_PATH * 2];
        if (g_f[i].done) continue;
        c = find_comp(g_f[i].comp); d = c ? find_dir(c->dir) : NULL;
        if (d && d->spath[0]) _snwprintf(rel, MAX_PATH * 2, L"%ls\\%ls", d->spath, g_f[i].name); else lstrcpynW(rel, g_f[i].name, MAX_PATH * 2);
        mk_path_join(sp, MAX_PATH * 2, srcdir, rel);
        if (!mk_file_exists(sp)) {   /* 短い名前で置かれている場合 */
            if (d && d->spath[0]) _snwprintf(rel, MAX_PATH * 2, L"%ls\\%ls", d->spath, g_f[i].sname); else lstrcpynW(rel, g_f[i].sname, MAX_PATH * 2);
            mk_path_join(sp, MAX_PATH * 2, srcdir, rel);
        }
        if (mk_file_exists(sp)) {
            mk_mkdirs_for_file(g_f[i].out);
            if (CopyFileW(sp, g_f[i].out, FALSE)) {
                SetFileAttributesW(g_f[i].out, GetFileAttributesW(g_f[i].out) & ~FILE_ATTRIBUTE_READONLY);
                g_f[i].done = 1; g_count++; mk_log(L"  %ls\r\n", g_f[i].out);
                continue;
            }
        }
        nmiss++;
        if (nmiss <= 10) mk_log(L"  見つからないファイル: %ls (%ls)\r\n", g_f[i].name, g_f[i].key);
    }
    MsiCloseHandle(db);
    mk_log(L"%d 個のファイルを展開しました (MSI のファイル数 %d、CAB %d 個)%ls\r\n", g_count, g_nf, ncab, nmiss ? L"。一部のファイルが見つかりません" : L"");
    free(g_d); free(g_c); free(g_f); g_d = NULL; g_c = NULL; g_f = NULL;
    return g_count;
}
