// Music library index: tags of every audio file on the card, grouped by artist, album, year and format,
// plus the liked tracks and the tracks matching the current search.
#pragma once
#include "audio.h"

typedef struct {
    char *path;
    char title[96], artist[96], album[96], year[8], genre[64];
    long mtime, size;
    int tagged;         // the tags were read (format 3); older cache entries are read again
} lib_track_t;

typedef struct {
    char key[96];       // group name: artist, album or year
    char sub[96];       // second line: artist (albums), empty otherwise
    int *idx;           // indexes into the track list
    int n;              // number of tracks
} lib_group_t;

// LIB_LIKES and LIB_SEARCH are single groups, rebuilt whenever the likes or the query change.
enum { LIB_ARTISTS = 0, LIB_ALBUMS = 1, LIB_YEARS = 2, LIB_FORMATS = 3, LIB_ALL = 4,
       LIB_LIKES = 5, LIB_SEARCH = 6, LIB_GENRES = 7, LIB_KINDS = 8 };

// Starts indexing the card. Returns 0 if a scan was started, 1 if the index is already loaded
// (unless force is set: then the card is rescanned, and files whose size and time did not change are not read again).
int lib_scan_start(const char *root, int force);
int lib_scan_running(void);
void lib_scan_progress(int *done, int *total);
void lib_scan_step(int budget);   // call from the main loop while lib_scan_running()
int lib_ready(void);              // an index exists for this session

int lib_ntracks(void);
const lib_track_t *lib_track(int i);
int lib_ngroups(int kind);
const lib_group_t *lib_group(int kind, int i);
int lib_find_path(const char *path);        // index of the track with this path, -1 if not indexed
const char *lib_track_format(const lib_track_t *t);   // "FLAC", "MP3", "M4A", "WAV" or "Прочее"
// Loads the saved index (and the likes) from the card at start-up. No scan: returns 0 if an index was loaded, -1 if there is none.
int lib_load_cache(void);

// Stops a running scan without changing the last finished index (used before the card is exported).
void lib_scan_abort(void);

// Likes are stored by path in their own file, so a rescan keeps them.
int lib_is_liked(const char *path);
// Returns 0, or -1 if the likes file could not be written (the change is kept in memory).
int lib_set_liked(const char *path, int on);
int lib_likes_count(void);                  // liked tracks that are in the index

// The tracks whose title, artist or album contains every word of the query (case and ё insensitive).
// An empty query leaves no search results.
void lib_set_search(const char *query);
