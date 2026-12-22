// Music library index. Tags come from FFmpeg (container metadata only, nothing is decoded).
//
// Two files on the card (folder ap80dev):
//   library.idx  the index. First line "#AP80LIB<TAB>2", then one record per track:
//                mtime, size, path, title, artist, album, year, tab-separated. Tabs, newlines,
//                carriage returns and backslashes inside a field are escaped as \t \n \r \\.
//                A file without the version line is the first format and is read as it is.
//   likes.txt    the liked tracks. First line "#AP80LIKES<TAB>1", then one escaped path per line.
// Both are written to a temporary name, flushed to the card and renamed over the old file,
// so an interrupted write leaves the previous version in place.
//
// A file whose size and modification time did not change keeps its cached tags, so a rescan only
// reads new or changed files. Scanning is incremental: lib_scan_step() handles a few files per call.
#include "library.h"
#include "search.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>

#define LIB_CACHE    "/mnt/sd_0/ap80dev/library.idx"
#define LIKES_FILE   "/mnt/sd_0/ap80dev/likes.txt"
#define IDX_HEADER   "#AP80LIB\t3"
#define LIKES_HEADER "#AP80LIKES\t1"
#define MAX_TRACKS  6000
#define PH_ARTIST   "Неизвестный исполнитель"
#define PH_ALBUM    "Без альбома"
#define PH_YEAR     "Без года"
#define PH_ALL      "Все песни"
#define PH_LIKES    "Лайки"
#define PH_SEARCH   "Поиск"
#define PH_GENRE    "Без жанра"

static const char *fmt_names[] = { "FLAC", "MP3", "M4A", "WAV", "Прочее" };
#define FMT_COUNT 5

static lib_track_t *tracks;          // ntracks entries, sorted by path
static int ntracks;
static lib_group_t *groups[LIB_KINDS];
static int ngroups[LIB_KINDS];
static int ready;

static struct {
    int active, done, total;
    char **paths;                    // files found on the card, not yet processed
    int np;
    lib_track_t *old;                // cached tags from the previous index, sorted by path
    int nold;
    lib_track_t *out;                // tracks processed so far
    int nout;
} scan;

static char **likes;                 // liked paths, sorted
static int nlikes, likes_cap, likes_read;
static srch_t query;                 // the compiled search query (nw = 0: none)

static void build_derived(void);

static void clean(char *s) { for (char *p = s; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' '; }
static void put(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src ? src : ""); }

static void free_groups(void) {
    for (int k = 0; k < LIB_KINDS; k++) {
        for (int i = 0; i < ngroups[k]; i++) free(groups[k][i].idx);
        free(groups[k]); groups[k] = NULL; ngroups[k] = 0;
    }
}

const char *lib_track_format(const lib_track_t *t) {
    const char *e = strrchr(t->path, '.');
    if (!e) return "Прочее";
    if (!strcasecmp(e, ".flac")) return "FLAC";
    if (!strcasecmp(e, ".mp3")) return "MP3";
    if (!strcasecmp(e, ".m4a") || !strcasecmp(e, ".mp4") || !strcasecmp(e, ".aac") || !strcasecmp(e, ".alac")) return "M4A";
    if (!strcasecmp(e, ".wav")) return "WAV";
    return "Прочее";
}

static void year_of(const char *s, char *out) {     // "2019-05-01" or "2019" -> "2019"
    int n = 0;
    for (const char *p = s; *p && n < 4; p++) if (*p >= '0' && *p <= '9') out[n++] = *p; else break;
    out[n] = 0;
    if (n < 4) out[0] = 0;
}
static void dict_get(AVDictionary *d, const char *key, char *dst, size_t n) {
    AVDictionaryEntry *e = av_dict_get(d, key, NULL, 0);
    if (e && e->value[0] && !dst[0]) snprintf(dst, n, "%s", e->value);
}
static void read_tags(const char *path, lib_track_t *t) {
    AVFormatContext *fc = NULL;
    if (avformat_open_input(&fc, path, NULL, NULL) == 0) {
        char date[32] = "";
        dict_get(fc->metadata, "title", t->title, sizeof t->title);
        dict_get(fc->metadata, "artist", t->artist, sizeof t->artist);
        dict_get(fc->metadata, "album_artist", t->artist, sizeof t->artist);
        dict_get(fc->metadata, "album", t->album, sizeof t->album);
        dict_get(fc->metadata, "genre", t->genre, sizeof t->genre);
        dict_get(fc->metadata, "date", date, sizeof date);
        dict_get(fc->metadata, "year", date, sizeof date);
        dict_get(fc->metadata, "TYER", date, sizeof date);
        year_of(date, t->year);
        avformat_close_input(&fc);
    }
    if (!t->title[0]) {                 // no title tag: the file name without the extension
        const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
        put(t->title, sizeof t->title, b);
        char *dot = strrchr(t->title, '.'); if (dot && dot != t->title) *dot = 0;
    }
    clean(t->title); clean(t->artist); clean(t->album); clean(t->genre);
    t->tagged = 1;
}

static int cmp_track_path(const void *a, const void *b) {
    return strcmp(((const lib_track_t *)a)->path, ((const lib_track_t *)b)->path);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// ---- file format helpers ----

static void chomp(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;
}

// Copies src to dst, undoing the escapes. dst must hold strlen(src) + 1 bytes.
static void unesc_into(char *dst, const char *src) {
    char *o = dst;
    for (const char *p = src; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            *o++ = *p == 't' ? '\t' : *p == 'n' ? '\n' : *p == 'r' ? '\r' : *p;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

// A display field: unescaped for version 2, copied as it is for version 1, never with control characters.
static void text_field(char *dst, size_t n, const char *src, int v) {
    if (v == 2) {
        char *t = malloc(strlen(src) + 1);
        if (t) { unesc_into(t, src); put(dst, n, t); free(t); }
        else put(dst, n, "");
    } else {
        put(dst, n, src);
    }
    clean(dst);
}

// Splits a record and fills t. Format 3 has eight fields (the genre last), older formats seven.
// Returns 0 if the record is malformed.
static int parse_record(char *line, int v, lib_track_t *t) {
    char *f[8];
    int k = 1, want = v >= 3 ? 8 : 7;
    f[0] = line;
    for (char *p = line; *p && k < want; p++) if (*p == '\t') { *p = 0; f[k++] = p + 1; }
    if (k != want) return 0;
    char *path = malloc(strlen(f[2]) + 1);
    if (!path) return 0;
    if (v >= 2) unesc_into(path, f[2]); else strcpy(path, f[2]);
    memset(t, 0, sizeof *t);
    t->path = path;
    t->mtime = atol(f[0]);
    t->size = atol(f[1]);
    text_field(t->title, sizeof t->title, f[3], v);
    text_field(t->artist, sizeof t->artist, f[4], v);
    text_field(t->album, sizeof t->album, f[5], v);
    text_field(t->year, sizeof t->year, f[6], v);
    if (v >= 3) { text_field(t->genre, sizeof t->genre, f[7], v); t->tagged = 1; }
    return 1;
}

static void put_escaped(FILE *f, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '\\': fputs("\\\\", f); break;
        case '\t': fputs("\\t", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        default: fputc(*s, f);
        }
    }
}

// Flushes and closes f, then renames tmp over dst. On failure the temporary file is removed.
static int commit_file(FILE *f, const char *tmp, const char *dst) {
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void load_cache(void) {
    scan.old = NULL; scan.nold = 0;
    FILE *f = fopen(LIB_CACHE, "r");
    if (!f) return;
    scan.old = calloc(MAX_TRACKS, sizeof *scan.old);
    char *line = NULL; size_t cap = 0;
    int v = 1, first = 1;
    while (scan.old && scan.nold < MAX_TRACKS && getline(&line, &cap, f) >= 0) {
        chomp(line);
        if (first) {
            first = 0;
            if (line[0] == '#') {
                if (!strcmp(line, IDX_HEADER)) v = 3;
                else if (!strcmp(line, "#AP80LIB\t2")) v = 2;
                else break;                              // a version this build does not know: rebuild
                continue;
            }
        }
        if (parse_record(line, v, &scan.old[scan.nold])) scan.nold++;
    }
    free(line);
    fclose(f);
    if (scan.old && !scan.nold) { free(scan.old); scan.old = NULL; }
    if (scan.nold) qsort(scan.old, scan.nold, sizeof *scan.old, cmp_track_path);
}

static lib_track_t *find_old(const char *path) {
    int lo = 0, hi = scan.nold - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(scan.old[mid].path, path);
        if (!c) return &scan.old[mid];
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static void write_cache(void) {
    char tmp[sizeof LIB_CACHE + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", LIB_CACHE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%s\n", IDX_HEADER);
    for (int i = 0; i < ntracks; i++) {
        const lib_track_t *t = &tracks[i];
        fprintf(f, "%ld\t%ld\t", t->mtime, t->size);
        put_escaped(f, t->path);   fputc('\t', f);
        put_escaped(f, t->title);  fputc('\t', f);
        put_escaped(f, t->artist); fputc('\t', f);
        put_escaped(f, t->album);  fputc('\t', f);
        put_escaped(f, t->year);   fputc('\t', f);
        put_escaped(f, t->genre);  fputc('\n', f);
    }
    commit_file(f, tmp, LIB_CACHE);
}

// ---- scanning ----

static void collect(const char *dir, int depth) {
    if (depth > 8 || scan.np >= MAX_TRACKS) return;
    DIR *d = opendir(dir); if (!d) return;
    struct dirent *e; char p[PATH_MAXLEN];
    while ((e = readdir(d)) && scan.np < MAX_TRACKS) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "ap80dev") || !strcmp(e->d_name, "System Volume Information")) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat s;
        if (stat(p, &s)) continue;
        if (S_ISDIR(s.st_mode)) collect(p, depth + 1);
        else if (audio_is_audio_file(e->d_name)) scan.paths[scan.np++] = strdup(p);
    }
    closedir(d);
}

static const char *key1_of(const lib_track_t *t, int kind) {
    if (kind == LIB_ARTISTS) return t->artist[0] ? t->artist : PH_ARTIST;
    if (kind == LIB_ALBUMS) return t->album[0] ? t->album : PH_ALBUM;
    if (kind == LIB_GENRES) return t->genre[0] ? t->genre : PH_GENRE;
    return t->year[0] ? t->year : PH_YEAR;
}
static const char *key2_of(const lib_track_t *t, int kind) {
    if (kind == LIB_ALBUMS) return t->artist[0] ? t->artist : PH_ARTIST;
    if (kind == LIB_ARTISTS) return t->album[0] ? t->album : PH_ALBUM;
    return "";
}
static int g_kind;
static int cmp_idx(const void *a, const void *b) {
    int i = *(const int *)a, j = *(const int *)b;
    const lib_track_t *x = &tracks[i], *y = &tracks[j];
    const char *k1 = key1_of(x, g_kind), *k2 = key1_of(y, g_kind);
    int ph1 = !strcmp(k1, PH_ARTIST) || !strcmp(k1, PH_ALBUM) || !strcmp(k1, PH_YEAR) || !strcmp(k1, PH_GENRE);
    int ph2 = !strcmp(k2, PH_ARTIST) || !strcmp(k2, PH_ALBUM) || !strcmp(k2, PH_YEAR) || !strcmp(k2, PH_GENRE);
    if (ph1 != ph2) return ph1 - ph2;                    // placeholders last
    int c;
    if (g_kind == LIB_YEARS) c = strcmp(k2, k1);         // newest year first
    else c = strcasecmp(k1, k2);
    if (c) return c;
    c = strcasecmp(key2_of(x, g_kind), key2_of(y, g_kind));
    if (c) return c;
    return i - j;                                        // keep path order inside a group
}
static void build_groups(int kind) {
    g_kind = kind;
    int *ord = malloc((ntracks ? ntracks : 1) * sizeof *ord);
    for (int i = 0; i < ntracks; i++) ord[i] = i;
    qsort(ord, ntracks, sizeof *ord, cmp_idx);
    int cap = 64; groups[kind] = malloc(cap * sizeof(lib_group_t)); ngroups[kind] = 0;
    for (int i = 0; i < ntracks; ) {
        int j = i + 1;
        const lib_track_t *first = &tracks[ord[i]];
        while (j < ntracks) {
            const lib_track_t *t = &tracks[ord[j]];
            if (strcmp(key1_of(t, kind), key1_of(first, kind))) break;
            if (kind == LIB_ALBUMS && strcmp(key2_of(t, kind), key2_of(first, kind))) break;
            j++;
        }
        if (ngroups[kind] == cap) { cap *= 2; groups[kind] = realloc(groups[kind], cap * sizeof(lib_group_t)); }
        lib_group_t *g = &groups[kind][ngroups[kind]++];
        put(g->key, sizeof g->key, key1_of(first, kind));
        put(g->sub, sizeof g->sub, kind == LIB_ALBUMS ? key2_of(first, kind) : "");
        g->n = j - i;
        g->idx = malloc(g->n * sizeof(int));
        memcpy(g->idx, ord + i, g->n * sizeof(int));
        i = j;
    }
    free(ord);
}

// One group per format that has tracks, in the order FLAC, MP3, M4A, WAV, other.
static void build_formats(void) {
    groups[LIB_FORMATS] = malloc(FMT_COUNT * sizeof(lib_group_t)); ngroups[LIB_FORMATS] = 0;
    for (int f = 0; f < FMT_COUNT; f++) {
        int n = 0;
        for (int i = 0; i < ntracks; i++) if (!strcmp(lib_track_format(&tracks[i]), fmt_names[f])) n++;
        if (!n) continue;
        lib_group_t *g = &groups[LIB_FORMATS][ngroups[LIB_FORMATS]++];
        put(g->key, sizeof g->key, fmt_names[f]);
        g->sub[0] = 0; g->n = n; g->idx = malloc(n * sizeof(int));
        int k = 0;
        for (int i = 0; i < ntracks; i++) if (!strcmp(lib_track_format(&tracks[i]), fmt_names[f])) g->idx[k++] = i;
    }
}

// "All songs": every track, sorted by artist, album, then title.
static int cmp_all(const void *a, const void *b) {
    int i = *(const int *)a, j = *(const int *)b;
    const lib_track_t *x = &tracks[i], *y = &tracks[j];
    int c = strcasecmp(x->artist[0] ? x->artist : "\x7f", y->artist[0] ? y->artist : "\x7f");
    if (c) return c;
    c = strcasecmp(x->album[0] ? x->album : "\x7f", y->album[0] ? y->album : "\x7f");
    if (c) return c;
    c = strcasecmp(x->title, y->title);
    if (c) return c;
    return i - j;
}
static void build_all(void) {
    groups[LIB_ALL] = malloc(sizeof(lib_group_t)); ngroups[LIB_ALL] = 0;
    if (!ntracks) return;
    lib_group_t *g = &groups[LIB_ALL][0];
    put(g->key, sizeof g->key, PH_ALL); g->sub[0] = 0;
    g->n = ntracks; g->idx = malloc(ntracks * sizeof(int));
    for (int i = 0; i < ntracks; i++) g->idx[i] = i;
    qsort(g->idx, ntracks, sizeof(int), cmp_all);
    ngroups[LIB_ALL] = 1;
}

// ---- likes ----

static void likes_load(void) {
    if (likes_read) return;
    likes_read = 1;
    FILE *f = fopen(LIKES_FILE, "r");
    if (!f) return;
    char *line = NULL; size_t cap = 0;
    int first = 1, ok = 1;
    while (getline(&line, &cap, f) >= 0) {
        chomp(line);
        if (first) {
            first = 0;
            if (strcmp(line, LIKES_HEADER)) { ok = 0; break; }
            continue;
        }
        if (!line[0]) continue;
        if (nlikes == likes_cap) {
            int nc = likes_cap ? likes_cap * 2 : 64;
            char **nl = realloc(likes, nc * sizeof *likes);
            if (!nl) break;
            likes = nl; likes_cap = nc;
        }
        char *p = malloc(strlen(line) + 1);
        if (!p) break;
        unesc_into(p, line);
        likes[nlikes++] = p;
    }
    free(line);
    fclose(f);
    if (!ok) {                                   // not our file: keep it aside instead of overwriting it
        char bad[sizeof LIKES_FILE + 8];
        snprintf(bad, sizeof bad, "%s.bad", LIKES_FILE);
        rename(LIKES_FILE, bad);
    }
    if (nlikes) qsort(likes, nlikes, sizeof *likes, cmp_str);
    int w = 0;                                   // drop duplicates
    for (int i = 0; i < nlikes; i++) {
        if (w && !strcmp(likes[w - 1], likes[i])) { free(likes[i]); continue; }
        likes[w++] = likes[i];
    }
    nlikes = w;
}

static int likes_pos(const char *path) {
    int lo = 0, hi = nlikes - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(likes[mid], path);
        if (!c) return mid;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return -lo - 1;                              // not found: -(insertion point) - 1
}

static int likes_save(void) {
    char tmp[sizeof LIKES_FILE + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", LIKES_FILE);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "%s\n", LIKES_HEADER);
    for (int i = 0; i < nlikes; i++) { put_escaped(f, likes[i]); fputc('\n', f); }
    return commit_file(f, tmp, LIKES_FILE);
}

int lib_is_liked(const char *path) {
    likes_load();
    return path && likes_pos(path) >= 0;
}

int lib_set_liked(const char *path, int on) {
    likes_load();
    if (!path || !path[0]) return -1;
    on = !!on;
    int p = likes_pos(path);
    if (on == (p >= 0)) return 0;                // nothing to change
    if (on) {
        if (nlikes == likes_cap) {
            int nc = likes_cap ? likes_cap * 2 : 64;
            char **nl = realloc(likes, nc * sizeof *likes);
            if (!nl) return -1;
            likes = nl; likes_cap = nc;
        }
        char *s = malloc(strlen(path) + 1);
        if (!s) return -1;
        strcpy(s, path);
        p = -p - 1;
        memmove(&likes[p + 1], &likes[p], (nlikes - p) * sizeof *likes);
        likes[p] = s;
        nlikes++;
    } else {
        free(likes[p]);
        memmove(&likes[p], &likes[p + 1], (nlikes - p - 1) * sizeof *likes);
        nlikes--;
    }
    int rc = likes_save();
    build_derived();
    return rc;
}

// ---- derived groups: likes and search results ----

static void free_kind(int kind) {
    for (int i = 0; i < ngroups[kind]; i++) free(groups[kind][i].idx);
    free(groups[kind]); groups[kind] = NULL; ngroups[kind] = 0;
}

static void make_group(int kind, const char *key, const int *idx, int n) {
    lib_group_t *g = malloc(sizeof *g);
    if (!g) return;
    groups[kind] = g; ngroups[kind] = 1;
    put(g->key, sizeof g->key, key);
    g->sub[0] = 0;
    g->n = n;
    g->idx = malloc((n ? n : 1) * sizeof(int));
    if (g->idx && n) memcpy(g->idx, idx, n * sizeof(int));
    if (!g->idx) g->n = 0;
}

static void build_derived(void) {
    free_kind(LIB_LIKES); free_kind(LIB_SEARCH);
    int *ord = malloc((ntracks + 1) * sizeof *ord);
    if (!ord) return;
    int n = 0;
    for (int i = 0; i < ntracks; i++) if (lib_is_liked(tracks[i].path)) ord[n++] = i;
    qsort(ord, n, sizeof *ord, cmp_all);
    make_group(LIB_LIKES, PH_LIKES, ord, n);
    n = 0;
    if (query.nw)
        for (int i = 0; i < ntracks; i++)
            if (srch_hit(&query, tracks[i].title, tracks[i].artist, tracks[i].album)) ord[n++] = i;
    qsort(ord, n, sizeof *ord, cmp_all);
    make_group(LIB_SEARCH, PH_SEARCH, ord, n);
    free(ord);
}

void lib_set_search(const char *q) {
    srch_compile(&query, q ? q : "");
    build_derived();
}

int lib_likes_count(void) {
    const lib_group_t *g = lib_group(LIB_LIKES, 0);
    return g ? g->n : 0;
}

// ---- index lifecycle ----

static void finish(void) {
    qsort(scan.out, scan.nout, sizeof *scan.out, cmp_track_path);
    free_groups();
    if (tracks) { for (int i = 0; i < ntracks; i++) free(tracks[i].path); free(tracks); }
    tracks = scan.out; ntracks = scan.nout;
    scan.out = NULL; scan.nout = 0;
    build_groups(LIB_ARTISTS);
    build_groups(LIB_ALBUMS);
    build_groups(LIB_YEARS);
    build_groups(LIB_GENRES);
    build_formats();
    build_all();
    build_derived();
    write_cache();
    for (int i = 0; i < scan.nold; i++) free(scan.old[i].path);
    free(scan.old); scan.old = NULL; scan.nold = 0;
    free(scan.paths); scan.paths = NULL; scan.np = 0;
    scan.active = 0; ready = 1;
}

int lib_scan_start(const char *root, int force) {
    if (scan.active) return 0;
    if (ready && !force) return 1;
    scan.paths = calloc(MAX_TRACKS, sizeof *scan.paths); scan.np = 0;
    scan.out = calloc(MAX_TRACKS, sizeof *scan.out); scan.nout = 0;
    if (!scan.paths || !scan.out) { free(scan.paths); free(scan.out); scan.paths = NULL; scan.out = NULL; return -1; }
    collect(root, 0);
    load_cache();
    scan.total = scan.np; scan.done = 0; scan.active = 1;
    if (!scan.np) finish();
    return 0;
}

int lib_load_cache(void) {
    if (ready) return 0;
    likes_load();
    load_cache();                                  // the saved tracks, sorted by path
    if (!scan.nold) return -1;
    free_groups();
    tracks = scan.old; ntracks = scan.nold;        // the cache entries become the index
    scan.old = NULL; scan.nold = 0;
    build_groups(LIB_ARTISTS);
    build_groups(LIB_ALBUMS);
    build_groups(LIB_YEARS);
    build_groups(LIB_GENRES);
    build_formats();
    build_all();
    build_derived();
    ready = 1;
    return 0;
}
int lib_scan_running(void) { return scan.active; }
void lib_scan_progress(int *done, int *total) { if (done) *done = scan.done; if (total) *total = scan.total; }
int lib_ready(void) { return ready; }

void lib_scan_step(int budget) {
    while (scan.active && budget-- > 0 && scan.done < scan.np && scan.nout < MAX_TRACKS) {
        char *path = scan.paths[scan.done];
        struct stat s;
        lib_track_t t; memset(&t, 0, sizeof t);
        t.path = path;
        if (!stat(path, &s)) {
            t.mtime = s.st_mtime; t.size = s.st_size;
            lib_track_t *old = find_old(path);
            if (old && old->tagged && old->mtime == t.mtime && old->size == t.size) {
                put(t.title, sizeof t.title, old->title); put(t.artist, sizeof t.artist, old->artist);
                put(t.album, sizeof t.album, old->album); put(t.year, sizeof t.year, old->year);
                put(t.genre, sizeof t.genre, old->genre); t.tagged = 1;
            } else read_tags(path, &t);
        }
        scan.out[scan.nout++] = t;
        scan.paths[scan.done] = NULL;   // ownership moved to the track
        scan.done++;
    }
    if (scan.active && scan.done >= scan.np) finish();
}

int lib_ntracks(void) { return ntracks; }
const lib_track_t *lib_track(int i) { return i >= 0 && i < ntracks ? &tracks[i] : NULL; }
int lib_ngroups(int kind) { return kind >= 0 && kind < LIB_KINDS ? ngroups[kind] : 0; }
const lib_group_t *lib_group(int kind, int i) {
    if (kind < 0 || kind >= LIB_KINDS || i < 0 || i >= ngroups[kind]) return NULL;
    return &groups[kind][i];
}
int lib_find_path(const char *path) {
    int lo = 0, hi = ntracks - 1;
    if (!path) return -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(tracks[mid].path, path);
        if (!c) return mid;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

void lib_scan_abort(void) {
    if (!scan.active) return;
    for (int i = scan.done; i < scan.np; i++) free(scan.paths[i]);   // not processed yet: still ours
    free(scan.paths); scan.paths = NULL; scan.np = 0;
    for (int i = 0; i < scan.nout; i++) free(scan.out[i].path);
    free(scan.out); scan.out = NULL; scan.nout = 0;
    for (int i = 0; i < scan.nold; i++) free(scan.old[i].path);
    free(scan.old); scan.old = NULL; scan.nold = 0;
    scan.active = 0; scan.done = scan.total = 0;
}
