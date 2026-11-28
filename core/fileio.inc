/* ---- file I/O HLE: Windows paths -> host game directory (case-insensitive) ---- */
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
static char game_root[900];
static int overlay_busy = 0;
static int current_cd = 1;   /* which CD directory is "inserted" at D:\Tempest\ */
#define MAXH 256
static FILE *hfile[MAXH];   // CreateFile handles: 0x1000 + idx
static FILE *fdtab[256];    // CRT fds: 3 + idx
static int files_log = 0;

static int ci_lookup(const char *dir, const char *name, char *outname) {
    DIR *d = opendir(dir); if (!d) return 0; struct dirent *e; int ok = 0;
    while ((e = readdir(d))) if (!strcasecmp(e->d_name, name)) { strcpy(outname, e->d_name); ok = 1; if (!strcmp(e->d_name, name)) break; }
    closedir(d); return ok;
}
/* returns 1 if the full path exists, 0 if only the parent exists (out holds parent/lastcomponent), -1 if parent missing */
static int resolve_path_raw(const char *win, char *out, size_t outsz) {
    char tmp[512]; size_t n = 0; const char *p = win;
    if (p[0] && p[1] == ':') p += 2;
    for (; *p && n < sizeof tmp - 1; p++) tmp[n++] = *p == '\\' ? '/' : *p;
    tmp[n] = 0;
    char cur[1024]; snprintf(cur, sizeof cur, "%s", game_root);
    char *t0 = tmp; while (*t0 == '/') t0++;
    if (!strncasecmp(t0, "tempest/", 8)) { t0 += 8; snprintf(cur, sizeof cur, "%s/CD%d", game_root, current_cd); }
    char *save = NULL, *tok = strtok_r(t0, "/", &save); int exists = 1;
    while (tok) {
        char *next = strtok_r(NULL, "/", &save);
        if (!strcmp(tok, ".") || !*tok) { tok = next; continue; }
        if (!strcmp(tok, "..")) { tok = next; continue; }
        char real[256];
        if (ci_lookup(cur, tok, real)) { strncat(cur, "/", sizeof cur - strlen(cur) - 1); strncat(cur, real, sizeof cur - strlen(cur) - 1); }
        else if (!next) { strncat(cur, "/", sizeof cur - strlen(cur) - 1); strncat(cur, tok, sizeof cur - strlen(cur) - 1); exists = 0; }
        else { snprintf(out, outsz, "%s/%s", cur, tok); return -1; }
        tok = next;
    }
    snprintf(out, outsz, "%s", cur);
    /* data that lives on the CD: if a relative path is not on the hard disk, look in the inserted CD directory */
    if (!exists && !overlay_busy && strncmp(cur, game_root, strlen(game_root)) == 0 && strncmp(cur + strlen(game_root), "/CD", 3) != 0) {
        char cdp[1024]; char rel[1024]; snprintf(rel, sizeof rel, "%s", win); if (rel[0] && rel[1] == ':') memmove(rel, rel + 2, strlen(rel) - 1);
        char alt[1024]; snprintf(alt, sizeof alt, "Tempest\\%s", rel[0] == '\\' ? rel + 1 : rel); overlay_busy = 1;
        int r2 = resolve_path_raw(alt, cdp, sizeof cdp); overlay_busy = 0;
        if (r2 == 1) { snprintf(out, outsz, "%s", cdp); return 1; }
    }
    return exists;
}

/* relative paths whose directory only exists on the CD (e.g. "objs\\x.spr") also fall back to the inserted CD */
static int resolve_path(const char *win, char *out, size_t outsz) {
    int r = resolve_path_raw(win, out, outsz);
    if (r == 1 || overlay_busy) return r;
    const char *p = win; if (p[0] && p[1] == ':') p += 2; while (*p == '\\' || *p == '/') p++;
    if (!strncasecmp(p, "tempest\\", 8) || !strncasecmp(p, "tempest/", 8)) return r;
    char alt[1100], cdp[1100]; snprintf(alt, sizeof alt, "Tempest\\%s", p);
    overlay_busy = 1; int r2 = resolve_path_raw(alt, cdp, sizeof cdp); overlay_busy = 0;
    if (r2 == 1) { snprintf(out, outsz, "%s", cdp); return 1; }
    return r;
}
static FILE *open_win(const char *name, int create_disp, int want_write) {
    char path[1100]; int r = resolve_path(name, path, sizeof path);
    FILE *f = NULL;
    if (files_log) fprintf(stderr, "  [open] \"%s\" -> %s (%s)\n", name, path, r == 1 ? "exists" : r == 0 ? "new" : "no dir");
    if (r < 0) return NULL;
    switch (create_disp) {
    case 1: if (r == 1) return NULL; f = fopen(path, "w+b"); break;
    case 2: f = fopen(path, "w+b"); break;
    case 3: if (r != 1) return NULL; f = fopen(path, want_write ? "r+b" : "rb"); break;
    default: f = fopen(path, r == 1 ? "r+b" : "w+b"); break;
    }
    return f;
}
static uint32_t h_CreateFileA(CPU *c) {
    int w = (ARG(1) & 0x40000000u) != 0;
    FILE *f = open_win(STR(ARG(0)), (int)ARG(4), w);
    if (!f) { last_error = 2; return 0xFFFFFFFFu; }
    for (int i = 0; i < MAXH; i++) if (!hfile[i]) { hfile[i] = f; return 0x1000 + i; }
    fclose(f); return 0xFFFFFFFFu;
}
static FILE *hget(uint32_t h) { return (h >= 0x1000 && h < 0x1000 + MAXH) ? hfile[h - 0x1000] : NULL; }
static uint32_t h_ReadFile(CPU *c) {
    FILE *f = hget(ARG(0)); if (!f) return 0;
    size_t n = fread(c->mem + ARG(1), 1, ARG(2), f); if (ARG(3)) m_wr32(c, ARG(3), (uint32_t)n); return 1; }
static uint32_t h_WriteFile(CPU *c) {
    FILE *f = hget(ARG(0)); if (!f) return 0;
    size_t n = fwrite(c->mem + ARG(1), 1, ARG(2), f); if (ARG(3)) m_wr32(c, ARG(3), (uint32_t)n); return 1; }
static uint32_t h_SetFilePointer(CPU *c) {
    FILE *f = hget(ARG(0)); if (!f) return 0xFFFFFFFFu;
    int wh = ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END;
    fseek(f, (int32_t)ARG(1), wh); return (uint32_t)ftell(f); }
static uint32_t h_GetFileSize(CPU *c) {
    FILE *f = hget(ARG(0)); if (!f) return 0xFFFFFFFFu;
    long cur_ = ftell(f); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, cur_, SEEK_SET);
    if (ARG(1)) m_wr32(c, ARG(1), 0); return (uint32_t)n; }
static uint32_t h_CloseHandle(CPU *c) { uint32_t h = ARG(0); FILE *f = hget(h); if (f) { fclose(f); hfile[h - 0x1000] = NULL; } return 1; }
static uint32_t h_FlushFileBuffers(CPU *c) { FILE *f = hget(ARG(0)); if (f) fflush(f); return 1; }
static uint32_t h_SetEndOfFile(CPU *c) { FILE *f = hget(ARG(0)); if (!f) return 0; fflush(f); long p = ftell(f); if (ftruncate(fileno(f), p)) return 0; return 1; }
static uint32_t h_GetDriveTypeA(CPU *c) {
    char l = STR(ARG(0))[0]; if (l >= 'a') l -= 32;
    if (l == 'D') return 5;      /* CD-ROM holding the game */
    if (l == 'C') return 3;      /* fixed disk */
    return 1;                    /* no root dir */
}
static uint32_t h_FindFirstFileA(CPU *c) {
    char path[1100]; if (resolve_path(STR(ARG(0)), path, sizeof path) != 1) { last_error = 2; return 0xFFFFFFFFu; }
    struct stat st; if (stat(path, &st)) { last_error = 2; return 0xFFFFFFFFu; }
    uint32_t d = ARG(1); memset(c->mem + d, 0, 320);
    m_wr32(c, d, S_ISDIR(st.st_mode) ? 0x10 : 0x80); m_wr32(c, d + 32, (uint32_t)st.st_size);
    const char *b = strrchr(path, '/'); strncpy((char *)c->mem + d + 44, b ? b + 1 : path, 259);
    return 0x2000; }
static uint32_t h_Sleep(CPU *c) { uint32_t ms = ARG(0); struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); return 0; }
/* CRT low-level io (DOOGI exports "__open" etc. -> _open) */
static uint32_t h_open(CPU *c) {
    int fl = (int)ARG(1); int acc = fl & 3; int creat = (fl & 0x100) != 0, trunc_ = (fl & 0x200) != 0;
    FILE *f = open_win(STR(ARG(0)), creat ? (trunc_ ? 2 : 4) : 3, acc != 0);
    if (!f) return 0xFFFFFFFFu;
    for (int i = 0; i < 256; i++) if (!fdtab[i]) { fdtab[i] = f; return 3 + i; }
    fclose(f); return 0xFFFFFFFFu; }
static uint32_t h_creat(CPU *c) { FILE *f = open_win(STR(ARG(0)), 2, 1); if (!f) return 0xFFFFFFFFu;
    for (int i = 0; i < 256; i++) if (!fdtab[i]) { fdtab[i] = f; return 3 + i; } fclose(f); return 0xFFFFFFFFu; }
static FILE *fdget(uint32_t fd) { return (fd >= 3 && fd < 259) ? fdtab[fd - 3] : NULL; }
static uint32_t h_read(CPU *c) { FILE *f = fdget(ARG(0)); if (!f) return 0xFFFFFFFFu; return (uint32_t)fread(c->mem + ARG(1), 1, ARG(2), f); }
static uint32_t h_write(CPU *c) { uint32_t fd = ARG(0); if (fd == 1 || fd == 2) return ARG(2); FILE *f = fdget(fd); if (!f) return 0xFFFFFFFFu; return (uint32_t)fwrite(c->mem + ARG(1), 1, ARG(2), f); }
static uint32_t h_close(CPU *c) { uint32_t fd = ARG(0); FILE *f = fdget(fd); if (f) { fclose(f); fdtab[fd - 3] = NULL; } return 0; }
