/* epiphany-webkit-debug — WebKit remote-inspector monitor daemon. */
#include "ewd.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static GMainLoop *loop;
static int pid_fd = -1;

static gboolean on_quit(gpointer data)
{
    g_message("received %s, shutting down", (const char *)data);
    g_main_loop_quit(loop);
    return G_SOURCE_CONTINUE;
}

static gboolean on_hup(gpointer data)
{
    devmgr_reload_config();
    return G_SOURCE_CONTINUE;
}

static gboolean on_usr1(gpointer data)
{
    devmgr_toggle_pause_all();
    return G_SOURCE_CONTINUE;
}

static gboolean on_usr2(gpointer data)
{
    ewd_request_reload();
    return G_SOURCE_CONTINUE;
}

static void daemonize(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(1);
    }
    if (pid > 0)
        _exit(0);
    setsid();
    pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(1);
    }
    if (pid > 0)
        _exit(0);
    umask(022);
    if (chdir("/") != 0)
        perror("chdir");
    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2)
            close(fd);
    }
}

static gboolean write_pidfile(GError **error)
{
    if (!cfg->pidfile || !*cfg->pidfile)
        return TRUE;
    pid_fd = open(cfg->pidfile, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (pid_fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "pidfile %s: %s", cfg->pidfile, g_strerror(errno));
        return FALSE;
    }
    if (flock(pid_fd, LOCK_EX | LOCK_NB) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "pidfile %s is locked: epiphany-webkit-debug already running?", cfg->pidfile);
        close(pid_fd);
        pid_fd = -1;
        return FALSE;
    }
    char buf[32];
    int n = g_snprintf(buf, sizeof buf, "%ld\n", (long)getpid());
    if (ftruncate(pid_fd, 0) != 0 || write(pid_fd, buf, n) != n) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "writing pidfile failed");
        return FALSE;
    }
    return TRUE;
}

int main(int argc, char **argv)
{
    g_autoptr(GError) err = NULL;
    ewd_reload_init(argc, argv);
    if (!config_parse(&argc, &argv, &err)) {
        g_printerr("epiphany-webkit-debug: %s\n", err->message);
        g_printerr("Try 'epiphany-webkit-debug --help'.\n");
        return 2;
    }
    if (cfg->daemonize)
        daemonize();
    ewd_log_init(cfg->daemonize, cfg->log_level);

    if (g_mkdir_with_parents(cfg->data_dir, 0755) != 0) {
        g_critical("cannot create data dir %s: %s", cfg->data_dir, g_strerror(errno));
        return 1;
    }
    if (!write_pidfile(&err)) {
        g_critical("%s", err->message);
        return 1;
    }

    g_message("epiphany-webkit-debug %s starting (data dir %s%s%s)", EWD_VERSION, cfg->data_dir,
              cfg->config_file ? ", config " : "", cfg->config_file ? cfg->config_file : "");
    loop = g_main_loop_new(NULL, FALSE);
    store_init();
    sessions_init();
    devmgr_init();
    if (!web_start(&err)) {
        g_critical("web server: %s", err->message);
        return 1;
    }
    if (!devmgr_load(&err)) {
        g_critical("%s", err->message);
        return 1;
    }

    g_unix_signal_add(SIGTERM, on_quit, "SIGTERM");
    g_unix_signal_add(SIGINT, on_quit, "SIGINT");
    g_unix_signal_add(SIGHUP, on_hup, NULL);
    g_unix_signal_add(SIGUSR1, on_usr1, NULL);
    g_unix_signal_add(SIGUSR2, on_usr2, NULL);
    signal(SIGPIPE, SIG_IGN);

    g_main_loop_run(loop);

    devmgr_shutdown();
    sessions_shutdown();
    web_stop();
    store_shutdown();
    g_main_loop_unref(loop);
    if (pid_fd >= 0) {
        unlink(cfg->pidfile);
        close(pid_fd);
    }
    g_message("bye");
    return 0;
}
