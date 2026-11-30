/* Event-driven folder-tree watch. See dirwatch.h. */

#include "dirwatch.h"

#include <stdlib.h>
#include <string.h>

/* ================================================================ Windows */
#if defined(_WIN32)
#include <windows.h>

struct DirWatch {
    HANDLE     change, stop, thread;
    DirWatchFn fn;
    void*      ud;
};

static DWORD WINAPI dw_thread(LPVOID p)
{
    DirWatch* w = (DirWatch*)p;
    HANDLE hs[2] = { w->stop, w->change };
    for (;;) {
        DWORD r = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
        if (r != WAIT_OBJECT_0 + 1) break;            /* stop, or failure */
        w->fn(w->ud);
        if (!FindNextChangeNotification(w->change)) break;
    }
    return 0;
}

DirWatch* dirwatch_start(const char* root, DirWatchFn fn, void* ud)
{
    if (!root || !*root || !fn) return NULL;
    wchar_t wr[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, root, -1, wr, 1024)) return NULL;
    DirWatch* w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->fn = fn; w->ud = ud;
    w->change = FindFirstChangeNotificationW(wr, TRUE,
                    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
    w->stop   = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (w->change == INVALID_HANDLE_VALUE || !w->stop) goto fail;
    w->thread = CreateThread(NULL, 0, dw_thread, w, 0, NULL);
    if (!w->thread) goto fail;
    return w;
fail:
    if (w->change && w->change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(w->change);
    if (w->stop) CloseHandle(w->stop);
    free(w);
    return NULL;
}

void dirwatch_stop(DirWatch* w)
{
    if (!w) return;
    SetEvent(w->stop);
    WaitForSingleObject(w->thread, INFINITE);
    CloseHandle(w->thread);
    FindCloseChangeNotification(w->change);
    CloseHandle(w->stop);
    free(w);
}

void dirwatch_set_dirs(DirWatch* w, const char* const* dirs, size_t n)
{
    (void)w; (void)dirs; (void)n;        /* the tree watch covers subfolders */
}

/* ================================================================== macOS */
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

struct DirWatch {
    FSEventStreamRef  stream;
    dispatch_queue_t  queue;
    DirWatchFn        fn;
    void*             ud;
};

static void dw_cb(ConstFSEventStreamRef s, void* info, size_t n, void* paths,
                  const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[])
{
    (void)s; (void)paths; (void)ids;
    DirWatch* w = (DirWatch*)info;
    const FSEventStreamEventFlags want =
        kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRemoved |
        kFSEventStreamEventFlagItemRenamed | kFSEventStreamEventFlagMustScanSubDirs |
        kFSEventStreamEventFlagRootChanged;
    for (size_t i = 0; i < n; ++i)
        if (flags[i] & want) { w->fn(w->ud); return; }
}

DirWatch* dirwatch_start(const char* root, DirWatchFn fn, void* ud)
{
    if (!root || !*root || !fn) return NULL;
    DirWatch* w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->fn = fn; w->ud = ud;
    CFStringRef p = CFStringCreateWithCString(NULL, root, kCFStringEncodingUTF8);
    if (!p) { free(w); return NULL; }
    CFArrayRef arr = CFArrayCreate(NULL, (const void**)&p, 1, &kCFTypeArrayCallBacks);
    CFRelease(p);
    FSEventStreamContext ctx = { 0, w, NULL, NULL, NULL };
    w->stream = FSEventStreamCreate(NULL, dw_cb, &ctx, arr, kFSEventStreamEventIdSinceNow,
                                    0.2,   /* seconds: coalesce bursts */
                                    kFSEventStreamCreateFlagFileEvents |
                                    kFSEventStreamCreateFlagNoDefer |
                                    kFSEventStreamCreateFlagWatchRoot);
    CFRelease(arr);
    if (!w->stream) { free(w); return NULL; }
    w->queue = dispatch_queue_create("descry.dirwatch", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(w->stream, w->queue);
    if (!FSEventStreamStart(w->stream)) {
        FSEventStreamInvalidate(w->stream);
        FSEventStreamRelease(w->stream);
        dispatch_release(w->queue);
        free(w);
        return NULL;
    }
    return w;
}

void dirwatch_stop(DirWatch* w)
{
    if (!w) return;
    FSEventStreamStop(w->stream);
    FSEventStreamInvalidate(w->stream);
    FSEventStreamRelease(w->stream);
    dispatch_sync(w->queue, ^{});           /* let a callback in flight finish */
    dispatch_release(w->queue);
    free(w);
}

void dirwatch_set_dirs(DirWatch* w, const char* const* dirs, size_t n)
{
    (void)w; (void)dirs; (void)n;        /* FSEvents watches the whole tree */
}

/* ================================================================== Linux */
#elif defined(__linux__)
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/inotify.h>
#include <unistd.h>

struct DirWatch {
    int        fd;            /* inotify */
    int        stop_pipe[2];
    pthread_t  thread;
    DirWatchFn fn;
    void*      ud;
    pthread_mutex_t mu;       /* guards wds */
    int*       wds;
    size_t     nwd, cap;
};

#define DW_MASK (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | \
                 IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)

static void* dw_thread(void* p)
{
    DirWatch* w = (DirWatch*)p;
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        struct pollfd fds[2] = { { w->fd, POLLIN, 0 }, { w->stop_pipe[0], POLLIN, 0 } };
        int r = poll(fds, 2, -1);              /* sleeps until an event */
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (fds[1].revents) break;
        if (!(fds[0].revents & POLLIN)) continue;
        int changed = 0;
        for (;;) {
            ssize_t n = read(w->fd, buf, sizeof buf);
            if (n <= 0) break;
            for (char* q = buf; q < buf + n; ) {
                struct inotify_event* ev = (struct inotify_event*)q;
                if (ev->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                IN_DELETE_SELF | IN_MOVE_SELF | IN_Q_OVERFLOW))
                    changed = 1;
                q += sizeof *ev + ev->len;
            }
        }
        if (changed) w->fn(w->ud);
    }
    return NULL;
}

DirWatch* dirwatch_start(const char* root, DirWatchFn fn, void* ud)
{
    if (!root || !*root || !fn) return NULL;
    DirWatch* w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->fn = fn; w->ud = ud;
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w->fd < 0) { free(w); return NULL; }
    if (pipe(w->stop_pipe) != 0) { close(w->fd); free(w); return NULL; }
    pthread_mutex_init(&w->mu, NULL);
    const char* one[1] = { root };
    dirwatch_set_dirs(w, one, 1);
    if (pthread_create(&w->thread, NULL, dw_thread, w) != 0) {
        close(w->fd); close(w->stop_pipe[0]); close(w->stop_pipe[1]);
        pthread_mutex_destroy(&w->mu);
        free(w->wds); free(w);
        return NULL;
    }
    return w;
}

void dirwatch_stop(DirWatch* w)
{
    if (!w) return;
    ssize_t r = write(w->stop_pipe[1], "x", 1);
    (void)r;
    pthread_join(w->thread, NULL);
    close(w->fd);                 /* drops every watch */
    close(w->stop_pipe[0]); close(w->stop_pipe[1]);
    pthread_mutex_destroy(&w->mu);
    free(w->wds);
    free(w);
}

void dirwatch_set_dirs(DirWatch* w, const char* const* dirs, size_t n)
{
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    /* Re-adding a watched folder returns its existing descriptor, so this
     * just covers new folders; ones that disappeared drop their watch on
     * their own (IN_IGNORED). The set never shrinks below what the kernel
     * still holds, which is harmless. */
    for (size_t i = 0; i < n; ++i) {
        int wd = inotify_add_watch(w->fd, dirs[i], DW_MASK);
        if (wd < 0) continue;     /* gone already, or out of watches */
        int seen = 0;
        for (size_t k = 0; k < w->nwd && !seen; ++k) seen = w->wds[k] == wd;
        if (seen) continue;
        if (w->nwd == w->cap) {
            size_t nc = w->cap ? w->cap * 2 : 64;
            int* nw = realloc(w->wds, nc * sizeof *nw);
            if (!nw) break;
            w->wds = nw; w->cap = nc;
        }
        w->wds[w->nwd++] = wd;
    }
    pthread_mutex_unlock(&w->mu);
}

/* ============================================================ elsewhere */
#else
DirWatch* dirwatch_start(const char* root, DirWatchFn fn, void* ud) { (void)root; (void)fn; (void)ud; return NULL; }
void      dirwatch_stop(DirWatch* w) { (void)w; }
void      dirwatch_set_dirs(DirWatch* w, const char* const* dirs, size_t n) { (void)w; (void)dirs; (void)n; }
#endif
