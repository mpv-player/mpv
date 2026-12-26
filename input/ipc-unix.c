/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "config.h"

#include "osdep/io.h"
#include "osdep/threads.h"

#include "common/common.h"
#include "common/global.h"
#include "common/msg.h"
#include "input/input.h"
#include "misc/path_utils.h"
#include "mpv/client.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "player/client.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#if (defined(__linux__) && defined(SO_PEERCRED)) || HAVE_GETPEEREID
#define HAVE_PEER_CHECK 1
#else
#define HAVE_PEER_CHECK 0
#endif

struct mp_ipc_ctx {
    struct mp_log *log;
    struct mp_client_api *client_api;
    // Accept files from other instances of the same user instead of JSON IPC
    // clients.
    bool instance;

    int listen_fd;
    mp_thread thread;
    int death_pipe[2];
};

struct client_arg {
    struct mp_log *log;
    struct mpv_handle *client;

    const char *client_name;
    int client_fd;
    bool close_client_fd;
    bool quit_on_close;

    bool writable;
};

static int ipc_write_str(struct client_arg *client, const char *buf)
{
    size_t count = strlen(buf);
    while (count > 0) {
        ssize_t rc = send(client->client_fd, buf, count, MSG_NOSIGNAL);
        if (rc <= 0) {
            if (rc == 0)
                return -1;

            if (errno == EBADF || errno == ENOTSOCK) {
                client->writable = false;
                return 0;
            }

            if (errno == EINTR || errno == EAGAIN)
                continue;

            return rc;
        }

        count -= rc;
        buf   += rc;
    }

    return 0;
}

static MP_THREAD_VOID client_thread(void *p)
{
    // We don't use MSG_NOSIGNAL because the moldy fruit OS doesn't support it.
    struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = SA_RESTART };
    sigfillset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, NULL);

    int rc;

    struct client_arg *arg = p;
    bstr client_msg = { talloc_strdup(NULL, ""), 0 };

    char *tname = talloc_asprintf(NULL, "ipc/%s", arg->client_name);
    mp_thread_set_name(tname);
    talloc_free(tname);

    int pipe_fd = mpv_get_wakeup_pipe(arg->client);
    if (pipe_fd < 0) {
        MP_ERR(arg, "Could not get wakeup pipe\n");
        goto done;
    }

    MP_VERBOSE(arg, "Client connected\n");

    struct pollfd fds[2] = {
        {.events = POLLIN, .fd = pipe_fd},
        {.events = POLLIN, .fd = arg->client_fd},
    };

    fcntl(arg->client_fd, F_SETFL, fcntl(arg->client_fd, F_GETFL, 0) | O_NONBLOCK);

    while (1) {
        rc = poll(fds, 2, 0);
        if (rc == 0)
            rc = poll(fds, 2, -1);
        if (rc < 0) {
            MP_ERR(arg, "Poll error\n");
            continue;
        }

        if (fds[0].revents & POLLIN) {
            mp_flush_wakeup_pipe(pipe_fd);

            while (1) {
                mpv_event *event = mpv_wait_event(arg->client, 0);

                if (event->event_id == MPV_EVENT_NONE)
                    break;

                if (event->event_id == MPV_EVENT_SHUTDOWN)
                    goto done;

                if (!arg->writable)
                    continue;

                char *event_msg = mp_json_encode_event(event);
                if (!event_msg) {
                    MP_ERR(arg, "Encoding error\n");
                    goto done;
                }

                rc = ipc_write_str(arg, event_msg);
                talloc_free(event_msg);
                if (rc < 0) {
                    MP_ERR(arg, "Write error (%s)\n", mp_strerror(errno));
                    goto done;
                }
            }
        }

        if (fds[1].revents & (POLLIN | POLLHUP | POLLNVAL)) {
            while (1) {
                char buf[128];
                bstr append = { buf, 0 };

                ssize_t bytes = read(arg->client_fd, buf, sizeof(buf));
                if (bytes < 0) {
                    if (errno == EAGAIN)
                        break;

                    MP_ERR(arg, "Read error (%s)\n", mp_strerror(errno));
                    goto done;
                }

                if (bytes == 0) {
                    MP_VERBOSE(arg, "Client disconnected\n");
                    goto done;
                }

                append.len = bytes;

                bstr_xappend(NULL, &client_msg, append);

                while (bstrchr(client_msg, '\n') != -1) {
                    char *reply_msg = mp_ipc_consume_next_command(arg->client,
                        NULL, &client_msg);

                    if (reply_msg && arg->writable) {
                        rc = ipc_write_str(arg, reply_msg);
                        if (rc < 0) {
                            MP_ERR(arg, "Write error (%s)\n", mp_strerror(errno));
                            talloc_free(reply_msg);
                            goto done;
                        }
                    }

                    talloc_free(reply_msg);
                }
            }
        }
    }

done:
    if (client_msg.len > 0)
        MP_WARN(arg, "Ignoring unterminated command on disconnect.\n");
    talloc_free(client_msg.start);
    if (arg->close_client_fd)
        close(arg->client_fd);
    struct mpv_handle *h = arg->client;
    bool quit = arg->quit_on_close;
    talloc_free(arg);
    if (quit) {
        mpv_terminate_destroy(h);
    } else {
        mpv_destroy(h);
    }
    MP_THREAD_RETURN();
}

static bool ipc_start_client(struct mp_ipc_ctx *ctx, struct client_arg *client,
                             bool free_on_init_fail)
{
    if (!client->client)
        client->client = mp_new_client(ctx->client_api, client->client_name);
    if (!client->client)
        goto err;

    client->log = mp_client_get_log(client->client);

    mp_thread client_thr;
    if (mp_thread_create(&client_thr, client_thread, client))
        goto err;
    mp_thread_detach(client_thr);

    return true;

err:
    if (free_on_init_fail) {
        if (client->client)
            mpv_destroy(client->client);

        if (client->close_client_fd)
            close(client->client_fd);
    }

    talloc_free(client);
    return false;
}

static void ipc_start_client_json(struct mp_ipc_ctx *ctx, int id, int fd)
{
    struct client_arg *client = talloc_ptrtype(NULL, client);
    *client = (struct client_arg){
        .client_name =
            id >= 0 ? talloc_asprintf(client, "ipc-%d", id) : "ipc",
        .client_fd = fd,
        .close_client_fd = id >= 0,
        .quit_on_close = id < 0,
        .writable = true,
    };

    ipc_start_client(ctx, client, true);
}

bool mp_ipc_start_anon_client(struct mp_ipc_ctx *ctx, struct mpv_handle *h,
                              int out_fd[2])
{
    int pair[2];
#ifdef SOCK_CLOEXEC
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
        return false;
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair))
        return false;
    mp_set_cloexec(pair[0]);
    mp_set_cloexec(pair[1]);
#endif

    struct client_arg *client = talloc_ptrtype(NULL, client);
    *client = (struct client_arg){
        .client = h,
        .client_name = mpv_client_name(h),
        .client_fd   = pair[1],
        .close_client_fd = true,
        .writable = true,
    };

    if (!ipc_start_client(ctx, client, false)) {
        close(pair[0]);
        close(pair[1]);
        return false;
    }

    out_fd[0] = pair[0];
    out_fd[1] = -1;
    return true;
}

// Fill in the socket address for path. Returns the address length, or 0 if
// the path is too long.
static socklen_t get_socket_addr(const char *path, struct sockaddr_un *addr)
{
    size_t path_len = strlen(path);
    if (path_len >= sizeof(addr->sun_path) - 1)
        return 0;

    *addr = (struct sockaddr_un){ .sun_family = AF_UNIX };
    memcpy(addr->sun_path, path, path_len);

    if (addr->sun_path[0] == '@') {
        addr->sun_path[0] = '\0';
        path_len--;
    }

    return offsetof(struct sockaddr_un, sun_path) + 1 + path_len;
}

static int create_socket(void)
{
#ifdef SOCK_CLOEXEC
    return socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0)
        mp_set_cloexec(fd);
    return fd;
#endif
}

// Return whether the process at the other end of the socket runs as the same
// user as this one.
static bool peer_is_same_user(int fd)
{
#if defined(__linux__) && defined(SO_PEERCRED)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) &&
           cred.uid == geteuid();
#elif HAVE_GETPEEREID
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#else
    return false;
#endif
}

static int listen_socket(struct mp_log *log, const char *path)
{
    struct sockaddr_un addr;
    socklen_t addr_len = get_socket_addr(path, &addr);
    int fd = addr_len ? create_socket() : -1;
    if (fd < 0) {
        mp_err(log, "Could not create IPC socket\n");
        return -1;
    }

    fchmod(fd, 0600);

    if (addr.sun_path[0])
        unlink(addr.sun_path);

    if (bind(fd, (struct sockaddr *) &addr, addr_len) < 0) {
        mp_err(log, "Could not bind IPC socket\n");
        goto error;
    }

    if (listen(fd, 10) < 0) {
        mp_err(log, "Could not listen on IPC socket\n");
        goto error;
    }

    mp_verbose(log, "Listening to IPC socket.\n");
    return fd;

error:
    close(fd);
    return -1;
}

struct instance_client {
    struct mpv_handle *client;
    int fd;
};

// Read the message of another instance until it closes the connection, and
// load its files.
static MP_THREAD_VOID instance_client_thread(void *p)
{
    struct instance_client *arg = p;
    struct mp_log *log = mp_client_get_log(arg->client);
    bstr msg = {0};

    mp_thread_set_name("ipc/instance");

    // Don't let a client that never closes the connection block this forever.
    struct timeval timeout = {.tv_sec = 10};
    setsockopt(arg->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    while (1) {
        char buf[4096];
        ssize_t rc = recv(arg->fd, buf, sizeof(buf), 0);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0) {
            mp_err(log, "Read error (%s)\n", mp_strerror(errno));
            break;
        }
        if (rc == 0) {
            mp_ipc_load_instance_files(arg->client, msg);
            break;
        }
        bstr_xappend(NULL, &msg, (bstr){buf, rc});
    }

    talloc_free(msg.start);
    close(arg->fd);
    mpv_destroy(arg->client);
    talloc_free(arg);
    MP_THREAD_RETURN();
}

static void ipc_start_instance_client(struct mp_ipc_ctx *ctx, int fd)
{
    if (!peer_is_same_user(fd)) {
        MP_WARN(ctx, "Rejecting connection from another user.\n");
        close(fd);
        return;
    }

    struct instance_client *arg = talloc_ptrtype(NULL, arg);
    *arg = (struct instance_client){
        .client = mp_new_client(ctx->client_api, "instance"),
        .fd = fd,
    };

    mp_thread thread;
    if (arg->client && !mp_thread_create(&thread, instance_client_thread, arg)) {
        mp_thread_detach(thread);
        return;
    }

    if (arg->client)
        mpv_destroy(arg->client);
    close(fd);
    talloc_free(arg);
}

static MP_THREAD_VOID ipc_thread(void *p)
{
    struct mp_ipc_ctx *arg = p;

    mp_thread_set_name("ipc/socket");

    int client_num = 0;

    struct pollfd fds[2] = {
        {.events = POLLIN, .fd = arg->death_pipe[0]},
        {.events = POLLIN, .fd = arg->listen_fd},
    };

    while (1) {
        int rc = poll(fds, 2, -1);
        if (rc < 0) {
            MP_ERR(arg, "Poll error\n");
            continue;
        }

        if (fds[0].revents & POLLIN)
            break;

        if (fds[1].revents & POLLIN) {
#ifdef SOCK_CLOEXEC
            int client_fd = accept4(arg->listen_fd, NULL, NULL, SOCK_CLOEXEC);
#else
            int client_fd = accept(arg->listen_fd, NULL, NULL);
            mp_set_cloexec(client_fd);
#endif
            if (client_fd < 0) {
                int err = errno;
                if (err == EINTR || err == ECONNABORTED)
                    continue;
                MP_ERR(arg, "Could not accept IPC client: %s\n", mp_strerror(err));
                if (err != EMFILE && err != ENFILE && err != ENOBUFS && err != ENOMEM)
                    break;
                // The client stays queued and keeps the socket readable, so
                // wait before trying again.
                poll(fds, 1, 100);
                continue;
            }

            if (arg->instance) {
                ipc_start_instance_client(arg, client_fd);
            } else {
                ipc_start_client_json(arg, client_num++, client_fd);
            }
        }
    }

    MP_THREAD_RETURN();
}

static struct mp_ipc_ctx *ipc_ctx_new(struct mp_client_api *client_api,
                                      struct mpv_global *global)
{
    struct mp_ipc_ctx *arg = talloc_ptrtype(NULL, arg);
    *arg = (struct mp_ipc_ctx){
        .log        = mp_log_new(arg, global->log, "ipc"),
        .client_api = client_api,
        .listen_fd  = -1,
        .death_pipe = {-1, -1},
    };
    return arg;
}

// Start accepting clients on arg->listen_fd. Frees arg on failure.
static struct mp_ipc_ctx *ipc_start_server(struct mp_ipc_ctx *arg)
{
    if (arg->listen_fd < 0)
        goto err;

    if (mp_make_wakeup_pipe(arg->death_pipe) < 0) {
        arg->death_pipe[0] = arg->death_pipe[1] = -1;
        goto err;
    }

    if (mp_thread_create(&arg->thread, ipc_thread, arg))
        goto err;

    return arg;

err:
    if (arg->death_pipe[0] >= 0) {
        close(arg->death_pipe[0]);
        close(arg->death_pipe[1]);
    }
    if (arg->listen_fd >= 0)
        close(arg->listen_fd);
    talloc_free(arg);
    return NULL;
}

struct mp_ipc_ctx *mp_init_ipc(struct mp_client_api *client_api,
                               struct mpv_global *global)
{
    struct MPOpts *opts = mp_get_config_group(NULL, global, &mp_opt_root);

    struct mp_ipc_ctx *arg = ipc_ctx_new(client_api, global);

    if (opts->ipc_client && opts->ipc_client[0]) {
        int fd = -1;
        bstr str = bstr0(opts->ipc_client);
        if (bstr_eatstart0(&str, "fd://") && str.len) {
            long long ll = bstrtoll(str, &str, 0);
            if (!str.len && ll >= 0 && ll <= INT_MAX)
                fd = ll;
        }
        if (fd < 0) {
            MP_ERR(arg, "Invalid IPC client argument: '%s'\n", opts->ipc_client);
        } else {
            mp_set_cloexec(fd);
            ipc_start_client_json(arg, -1, fd);
        }
    }

    char *path = mp_get_user_path(NULL, global, opts->ipc_path);
    if (path && path[0])
        arg->listen_fd = listen_socket(arg->log, path);
    talloc_free(path);
    talloc_free(opts);

    return ipc_start_server(arg);
}

void mp_uninit_ipc(struct mp_ipc_ctx *arg)
{
    if (!arg)
        return;

    (void)write(arg->death_pipe[1], &(char){0}, 1);
    mp_thread_join(arg->thread);

    close(arg->death_pipe[0]);
    close(arg->death_pipe[1]);
    close(arg->listen_fd);
    talloc_free(arg);
}

// Connect to the socket at path. Returns -1 if no process of the same user is
// listening on it.
static int connect_socket(const char *path)
{
    struct sockaddr_un addr;
    socklen_t addr_len = get_socket_addr(path, &addr);
    int fd = addr_len ? create_socket() : -1;
    if (fd < 0)
        return -1;

#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){1}, sizeof(int));
#endif
    // Don't wait forever for an unresponsive instance.
    struct timeval timeout = {.tv_sec = 10};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    if (connect(fd, (struct sockaddr *) &addr, addr_len) ||
        !peer_is_same_user(fd))
    {
        close(fd);
        return -1;
    }

    return fd;
}

static bool send_data(int fd, const char *data)
{
    size_t count = strlen(data);
    while (count > 0) {
        ssize_t rc = send(fd, data, count, MSG_NOSIGNAL);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            return false;
        data  += rc;
        count -= rc;
    }
    return true;
}

// Return the path of the instance socket without extension.
static char *get_instance_path(void *ta_parent, struct mpv_global *global,
                               const char *name)
{
    // This directory is only accessible by the user.
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (dir && dir[0] == '/') {
        char *file = talloc_asprintf(NULL, "mpv-instance-%s", name);
        char *path = mp_path_join(ta_parent, dir, file);
        talloc_free(file);
        return path;
    }

    mp_mk_user_dir(global, "cache", "");
    char *file = talloc_asprintf(NULL, "instance-%s", name);
    char *path = mp_find_user_file(ta_parent, global, "cache", file);
    talloc_free(file);
    return path;
}

struct mp_ipc_ctx *mp_init_instance(struct mp_client_api *client_api,
                                    struct mpv_global *global, const char *name,
                                    const char *msg, bool *forwarded)
{
    *forwarded = false;

    struct mp_ipc_ctx *arg = ipc_ctx_new(client_api, global);
    arg->instance = true;

    if (!HAVE_PEER_CHECK) {
        MP_WARN(arg, "--instance-name is not supported on this platform.\n");
        talloc_free(arg);
        return NULL;
    }

    char *base = get_instance_path(arg, global, name);
    if (!base) {
        talloc_free(arg);
        return NULL;
    }
    char *path = talloc_asprintf(arg, "%s.sock", base);
    char *lock_path = talloc_asprintf(arg, "%s.lock", base);

    // Hold a lock until listening, so that of multiple instances started at
    // the same time only one listens, and the others send their files to it.
    int lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX)) {
        MP_ERR(arg, "Could not lock '%s': %s\n", lock_path, mp_strerror(errno));
        goto done;
    }

    int fd = connect_socket(path);
    if (fd >= 0) {
        MP_VERBOSE(arg, "Another instance is listening on '%s'.\n", path);
        if (msg)
            *forwarded = send_data(fd, msg);
        close(fd);
        goto done;
    }

    arg->listen_fd = listen_socket(arg->log, path);

done:
    if (lock_fd >= 0)
        close(lock_fd);

    return ipc_start_server(arg);
}
