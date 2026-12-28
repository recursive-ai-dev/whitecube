/* whitecube-bus: startup, hardening, socket setup, CLI. */
#include "whitecube_bus.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static const char *DEFAULT_ALLOW[] = {
    "org.whitecube.*",
    "ca.desrt.dconf",
    "org.a11y.Bus",
    "org.a11y.atspi.*",
    "org.freedesktop.Notifications",
    "org.freedesktop.portal.*",
    "org.freedesktop.impl.portal.*",
    "org.freedesktop.ScreenSaver",
    "org.freedesktop.FileManager1",
    "org.freedesktop.ReserveDevice1.*",
    "org.gtk.Notifications",
    "org.gtk.vfs.*",
    "org.kde.StatusNotifierWatcher",
    "org.kde.StatusNotifierItem-*",
    "org.mpris.MediaPlayer2.*",
};

struct notify_ctx {
    int fd;
    struct sockaddr_un sa;
    socklen_t slen;
};

static struct notify_ctx prepare_systemd_ready(void)
{
    struct notify_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.fd = -1;
    const char *ns = getenv("NOTIFY_SOCKET");
    if (!ns || !*ns || strlen(ns) >= sizeof(ctx.sa.sun_path)) return ctx;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return ctx;
    ctx.sa.sun_family = AF_UNIX;
    if (ns[0] == '@') {
        size_t n = strlen(ns);
        memcpy(ctx.sa.sun_path, ns, n);
        ctx.sa.sun_path[0] = 0;
        ctx.slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n);
        ctx.fd = fd;
    } else if (ns[0] == '/') {
        size_t n = strlen(ns);
        memcpy(ctx.sa.sun_path, ns, n);
        ctx.slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1);
        ctx.fd = fd;
    } else {
        close(fd);
    }
    return ctx;
}

static void finish_systemd_ready(struct notify_ctx *ctx, bool send)
{
    if (ctx->fd < 0) return;
    if (send) {
        (void)sendto(ctx->fd, "READY=1\n", 8, MSG_NOSIGNAL,
                     (struct sockaddr *)&ctx->sa, ctx->slen);
    }
    close(ctx->fd);
    ctx->fd = -1;
}

static void usage(FILE *out)
{
    fprintf(out,
        "whitecube-bus " WC_VERSION " - hardened D-Bus session broker\n"
        "usage: whitecube-bus [options]\n"
        "  --socket PATH          listen path (default $XDG_RUNTIME_DIR/bus)\n"
        "  --allow PATTERN        permit RequestName for PATTERN (repeatable; 'foo.*' prefix)\n"
        "  --allow-file FILE      read patterns from FILE, one per line\n"
        "  --audit                one-line routing log to stderr\n"
        "  --seccomp[=kill]       apply syscall filter after bind (default: errno mode)\n"
        "  --allow-insecure-dir   permit a group/world accessible parent dir (testing only)\n"
        "  --allow-monitor        enable D-Bus BecomeMonitor (can expose message contents and FDs)\n"
        "  --help | --version\n");
}

static void close_inherited(void)
{
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3, ~0U, 0) == 0) return;
#endif
    for (int fd = 3; fd < 4096; fd++) close(fd);
}

static int check_parent(const char *path, bool strict)
{
    char buf[4096];
    if (!path || path[0] != '/') { fprintf(stderr, "socket path must be absolute\n"); return -1; }
    snprintf(buf, sizeof buf, "%s", path);
    char *slash = strrchr(buf, '/');
    if (!slash) { fprintf(stderr, "socket path must be absolute\n"); return -1; }
    if (slash == buf) slash[1] = 0; else *slash = 0;

    struct stat st;
    if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "parent directory '%s' is not a directory\n", buf);
        return -1;
    }
    bool root_sticky = st.st_uid == 0 && (st.st_mode & S_ISVTX);
    if (st.st_uid != getuid() && (strict || !root_sticky)) {
        fprintf(stderr, "parent directory '%s' is not owned by uid %lu\n",
                buf, (unsigned long)getuid());
        return -1;
    }
    if (strict) {
        if ((st.st_mode & 0777) != 0700) {
            fprintf(stderr, "parent directory '%s' must be mode 0700 (is %04o)\n",
                    buf, (unsigned)(st.st_mode & 0777));
            return -1;
        }
    }
    return 0;
}

static int listen_unix(const char *path)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    if (strlen(path) >= sizeof sa.sun_path) {
        fprintf(stderr, "socket path too long\n");
        return -1;
    }
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) { fprintf(stderr, "'%s' exists and is not a socket\n", path); return -1; }
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (probe < 0) { perror("socket probe"); return -1; }
        int rc = connect(probe, (struct sockaddr *)&sa, sizeof sa);
        int err = errno;
        close(probe);
        if (rc == 0 || (rc < 0 && err != ECONNREFUSED)) {
            fprintf(stderr, "a bus may already be listening on '%s' (probe: %s)\n", path,
                    rc == 0 ? "connected" : strerror(err));
            return -1;
        }
        if (unlink(path) != 0) { perror("unlink stale socket"); return -1; }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return -1; }
    mode_t old = umask(0177);
    int rc = bind(fd, (struct sockaddr *)&sa, sizeof sa);
    umask(old);
    if (rc != 0) { perror("bind"); close(fd); return -1; }
    if (listen(fd, 128) != 0) { perror("listen"); close(fd); unlink(path); return -1; }
    return fd;
}

static int load_allow_file(Options *o, const char *file)
{
    FILE *f = fopen(file, "re");
    if (!f) { perror(file); return -1; }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' '))
            line[--n] = 0;
        if (!n || line[0] == '#') continue;
        char **next = realloc(o->allow, (o->n_allow + 1) * sizeof(char *));
        if (!next) { free(line); fclose(f); return -1; }
        o->allow = next;
        o->allow[o->n_allow++] = strdup(line);
        if (!o->allow[o->n_allow - 1]) { free(line); fclose(f); return -1; }
    }
    free(line);
    fclose(f);
    return 0;
}

static void free_allow(Options *o)
{
    for (size_t i = 0; i < o->n_allow; i++) free(o->allow[i]);
    free(o->allow);
    o->allow = NULL;
    o->n_allow = 0;
}

int main(int argc, char **argv)
{
    Options o;
    memset(&o, 0, sizeof o);
    const char *sock = NULL;

    close_inherited();
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--socket") && i + 1 < argc) { sock = argv[++i]; }
        else if (!strcmp(a, "--audit")) o.audit = true;
        else if (!strcmp(a, "--seccomp")) o.seccomp = 1;
        else if (!strcmp(a, "--seccomp=kill")) o.seccomp = 2;
        else if (!strcmp(a, "--allow-insecure-dir")) o.allow_insecure_dir = true;
        else if (!strcmp(a, "--allow-monitor")) o.allow_monitor = true;
        else if (!strcmp(a, "--allow") && i + 1 < argc) {
            char **next = realloc(o.allow, (o.n_allow + 1) * sizeof(char *));
            if (!next) { free_allow(&o); return 1; }
            o.allow = next;
            o.allow[o.n_allow++] = strdup(argv[++i]);
            if (!o.allow[o.n_allow - 1]) { free_allow(&o); return 1; }
        }
        else if (!strcmp(a, "--allow-file") && i + 1 < argc) { if (load_allow_file(&o, argv[++i])) { free_allow(&o); return 1; } }
        else if (!strcmp(a, "--version")) { free_allow(&o); puts("whitecube-bus " WC_VERSION); return 0; }
        else if (!strcmp(a, "--help")) { free_allow(&o); usage(stdout); return 0; }
        else { free_allow(&o); usage(stderr); return 2; }
    }

    char defpath[4096];
    if (!sock) {
        const char *xrd = getenv("XDG_RUNTIME_DIR");
        if (!xrd || !*xrd) { fprintf(stderr, "XDG_RUNTIME_DIR is not set\n"); free_allow(&o); return 1; }
        snprintf(defpath, sizeof defpath, "%s/bus", xrd);
        sock = defpath;
    }
    if (check_parent(sock, !o.allow_insecure_dir) != 0) { free_allow(&o); return 1; }

    for (size_t i = 0; i < sizeof DEFAULT_ALLOW / sizeof DEFAULT_ALLOW[0]; i++) {
        char **next = realloc(o.allow, (o.n_allow + 1) * sizeof(char *));
        if (!next) { free_allow(&o); return 1; }
        o.allow = next;
        o.allow[o.n_allow++] = strdup(DEFAULT_ALLOW[i]);
        if (!o.allow[o.n_allow - 1]) { free_allow(&o); return 1; }
    }
    if (access("/etc/whitecube/bus-allow.conf", R_OK) == 0) {
        if (load_allow_file(&o, "/etc/whitecube/bus-allow.conf")) { free_allow(&o); return 1; }
    }

    int lfd = listen_unix(sock);
    if (lfd < 0) { free_allow(&o); return 1; }
    o.socket_path = sock;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    /* Block termination signals before seccomp so bus_loop() can sleep indefinitely
     * in epoll_pwait() with zero idle wakeups and race-free signal delivery. */
    sigset_t stop_mask;
    sigemptyset(&stop_mask);
    sigaddset(&stop_mask, SIGTERM);
    sigaddset(&stop_mask, SIGINT);
    sigaddset(&stop_mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &stop_mask, NULL);

    Bus *b = bus_new(&o, lfd);
    if (!b) { fprintf(stderr, "bus_new failed\n"); free_allow(&o); close(lfd); unlink(sock); return 1; }

    /* Emit before the filter is installed so stdio buffers are already allocated. */
    fprintf(stderr, "whitecube-bus " WC_VERSION " listening on %s (uid=%lu pid=%ld)\n",
            sock, (unsigned long)getuid(), (long)getpid());
    fflush(stderr);
    struct notify_ctx nctx = prepare_systemd_ready();
    if (o.seccomp && wc_seccomp_apply(o.seccomp) != 0) {
        fprintf(stderr, "seccomp filter could not be installed\n");
        finish_systemd_ready(&nctx, false);
        bus_destroy(b);
        free_allow(&o);
        close(lfd);
        unlink(sock);
        return 1;
    }
    finish_systemd_ready(&nctx, true);

    int rc = bus_loop(b, &g_stop);
    bus_destroy(b);
    free_allow(&o);
    close(lfd);
    unlink(sock);
    fprintf(stderr, "whitecube-bus stopped\n");
    return rc == 0 ? 0 : 1;
}
