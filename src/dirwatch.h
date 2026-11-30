#ifndef DESCRY_DIRWATCH_H
#define DESCRY_DIRWATCH_H

#include <stddef.h>

/* Event-driven watch on a folder tree: the operating system tells us when
 * an entry is added, removed or renamed anywhere under `root`. Nothing is
 * polled -- the watcher's thread sleeps in the OS until something happens.
 *
 *   Windows  FindFirstChangeNotification on the tree (file + folder names)
 *   macOS    FSEvents, file-level, created / removed / renamed only
 *   Linux    inotify, one watch per folder (dirwatch_set_dirs keeps the
 *            set in step with the vault's folders)
 *
 * `on_change` runs on the watcher's own thread: keep it to setting a flag
 * and waking the main loop. Changes to a file's contents are not reported. */

typedef struct DirWatch DirWatch;
typedef void (*DirWatchFn)(void* ud);

/* NULL if the platform offers no watch for `root`. */
DirWatch* dirwatch_start(const char* root, DirWatchFn on_change, void* ud);
void      dirwatch_stop (DirWatch* w);

/* Linux: watch exactly these folders (the root plus every subfolder the
 * vault lists); call after each rescan so new folders are covered. A no-op
 * elsewhere, where the OS watches the whole tree on its own. */
void      dirwatch_set_dirs(DirWatch* w, const char* const* dirs, size_t n);

#endif
