#pragma once
// The playlist: the list the player was started with (a search, the likes, an ID3 list or a folder).
// It is kept on the card in the order it was started (before shuffle), so it survives power-off.
#define PL_FILE "/mnt/sd_0/ap80dev/queue.txt"

int  pl_load(char ***out);                         // new array, free with pl_free; returns the count (0 if none)
int  pl_save(char **paths, int n);                 // writes the list; 0 or -1
void pl_free(char **list, int n);
int  pl_find(char **list, int n, const char *path);   // index, -1 if absent

// Starts playing `list` at `index`. Takes ownership of the list and of its strings; saves it to the card.
void pl_apply(char **list, int n, int index, double pos, int autoplay);
// Adds a track: after the current one (after = 1) or at the end. Starts playback if nothing is playing.
// Positions in the functions below are play positions: the order shown on the playlist screen.
int  pl_order(char ***out);                         // what plays next (shuffle included), free with pl_free; the saved list when nothing plays
int  pl_insert(const char *path, int after);
// Removes the entry at play position i, keeping the current track playing when it is not the one removed.
int  pl_remove_at(int i);
int  pl_index(const char *path);                    // play position of the track, -1 if absent
void pl_play(int index);                            // plays from this play position; the order is kept
