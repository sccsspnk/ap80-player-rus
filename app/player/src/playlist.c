#include "playlist.h"
#include "audio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PL_HEADER "#AP80QUEUE\t1"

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

int pl_save(char **paths, int n) {
    char tmp[sizeof PL_FILE + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", PL_FILE);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "%s\n", PL_HEADER);
    for (int i = 0; i < n; i++) { put_escaped(f, paths[i]); fputc('\n', f); }
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, PL_FILE) != 0) { unlink(tmp); return -1; }
    return 0;
}

int pl_load(char ***out) {
    *out = NULL;
    FILE *f = fopen(PL_FILE, "r");
    if (!f) return 0;
    char *line = NULL; size_t cap = 0;
    int n = 0, cap_n = 0, first = 1;
    char **list = NULL;
    while (getline(&line, &cap, f) >= 0) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
        if (first) { first = 0; if (strcmp(line, PL_HEADER)) break; continue; }
        if (!line[0]) continue;
        if (n == cap_n) {
            int nc = cap_n ? cap_n * 2 : 64;
            char **nl = realloc(list, nc * sizeof *list);
            if (!nl) break;
            list = nl; cap_n = nc;
        }
        char *p = malloc(len + 1), *o = p;
        if (!p) break;
        for (const char *q = line; *q; q++) {
            if (*q == '\\' && q[1]) { q++; *o++ = *q == 't' ? '\t' : *q == 'n' ? '\n' : *q == 'r' ? '\r' : *q; }
            else *o++ = *q;
        }
        *o = 0;
        list[n++] = p;
    }
    free(line);
    fclose(f);
    *out = list;
    return n;
}

void pl_free(char **list, int n) {
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
}

int pl_find(char **list, int n, const char *path) {
    if (!path) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(list[i], path)) return i;
    return -1;
}

void pl_apply(char **list, int n, int index, double pos, int autoplay) {
    pl_save(list, n);                       // a failed write only means the list is not kept across power-off
    audio_set_queue(list, n, index, pos, autoplay);
}

// Keeps the file in the order the playlist was started in (the play order changes with shuffle).
static void save_original(void) {
    char **v = NULL; int n = audio_queue_copy(&v, 1);
    pl_save(v, n);
    pl_free(v, n);
}

int pl_order(char ***out) {
    audio_status_t st; audio_status(&st);
    if (st.has_queue) return audio_queue_copy(out, 0);      // what plays next, shuffle included
    return pl_load(out);                                    // nothing playing: the saved list
}

int pl_insert(const char *path, int after) {
    audio_status_t st; audio_status(&st);
    if (!st.has_queue) {                                    // nothing playing: the track starts a new playlist
        char **one = malloc(sizeof *one);
        if (!one) return -1;
        one[0] = strdup(path);
        if (!one[0]) { free(one); return -1; }
        pl_apply(one, 1, 0, 0, 1);
        return 0;
    }
    char *dup = strdup(path);
    if (!dup || audio_queue_insert(dup, after)) return -1;
    save_original();
    return 0;
}

int pl_remove_at(int i) {
    audio_status_t st; audio_status(&st);
    if (st.has_queue) {
        if (audio_queue_remove(i)) return -1;
        save_original();
        return 0;
    }
    char **list = NULL;                                     // nothing playing: edit the saved list only
    int n = pl_load(&list);
    if (i < 0 || i >= n) { pl_free(list, n); return -1; }
    free(list[i]);
    memmove(&list[i], &list[i + 1], (n - i - 1) * sizeof *list);
    n--;
    pl_save(list, n);
    pl_free(list, n);
    return 0;
}

int pl_index(const char *path) {                            // play position of the track, -1 if absent
    audio_status_t st; audio_status(&st);
    if (st.has_queue) return audio_queue_find(path);
    char **list = NULL;
    int n = pl_load(&list);
    int i = pl_find(list, n, path);
    pl_free(list, n);
    return i;
}

void pl_play(int index) {
    audio_status_t st; audio_status(&st);
    if (st.has_queue) { audio_play_index(index); return; }  // keeps the order shown on the screen
    char **list = NULL;
    int n = pl_load(&list);
    if (index < 0 || index >= n) { pl_free(list, n); return; }
    pl_apply(list, n, index, 0, 1);
}
