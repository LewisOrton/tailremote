#include "tr_input.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    TR_HYPR_TIMEOUT_MS = 1000,
    TR_HYPR_MAX_JSON   = 2 * 1024 * 1024, /* 2 MiB */
};

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void set_fd_flags(int fd, bool nonblock, bool cloexec) {
    if (nonblock) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    if (cloexec) {
        int fdfl = fcntl(fd, F_GETFD, 0);
        if (fdfl >= 0) (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    }
}

static char *run_hyprctl_json(const char *subcmd) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return NULL;
    }
    set_fd_flags(pipefd[0], false, true);
    set_fd_flags(pipefd[1], false, true);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }

    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        (void)dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);

        char sub_copy[64];
        snprintf(sub_copy, sizeof(sub_copy), "%s", subcmd);
        char *argv[] = { "hyprctl", "-j", sub_copy, NULL };
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pipefd[1]);
    set_fd_flags(pipefd[0], true, false);

    size_t cap = 8192;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return NULL;
    }

    const int64_t deadline = monotonic_ms() + TR_HYPR_TIMEOUT_MS;
    bool ok = true;
    for (;;) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            ok = false;
            break;
        }
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (pr == 0) {
            ok = false;
            break;
        }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            char chunk[4096];
            ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
            if (n > 0) {
                if (len + (size_t)n >= TR_HYPR_MAX_JSON) {
                    ok = false;
                    break;
                }
                if (len + (size_t)n + 1 > cap) {
                    size_t ncap = cap * 2;
                    while (ncap < len + (size_t)n + 1) ncap *= 2;
                    char *nb = (char *)realloc(buf, ncap);
                    if (!nb) {
                        ok = false;
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                memcpy(buf + len, chunk, (size_t)n);
                len += (size_t)n;
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ok = false;
                break;
            }
        } else if (pfd.revents & (POLLERR | POLLNVAL)) {
            ok = false;
            break;
        }
    }

    close(pipefd[0]);

    int status = 0;
    if (!ok) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        free(buf);
        return NULL;
    }

    /* Reap with bounded wait */
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) {
            ok = false;
            break;
        }
        if (monotonic_ms() >= deadline) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            ok = false;
            break;
        }
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }

    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return NULL;
    }

    buf[len] = '\0';
    return buf;
}

/* ---------- Minimal Zero-Dependency JSON Scanner ---------- */

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    return p;
}

static const char *json_parse_string(const char *p, char *out, size_t cap) {
    if (*p != '"') {
        return NULL;
    }
    ++p;
    size_t w = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (!*p) return NULL;
            char esc = *p++;
            switch (esc) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u':
                /* Skip 4 hex digits; emit ASCII if in 0x20..0x7E else '?' */
                if (isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1]) &&
                    isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3])) {
                    char hex[5] = { p[0], p[1], p[2], p[3], '\0' };
                    unsigned long cp = strtoul(hex, NULL, 16);
                    p += 4;
                    c = (cp >= 0x20 && cp <= 0x7E) ? (unsigned char)cp : (unsigned char)'?';
                } else {
                    c = '?';
                }
                break;
            default:
                c = (unsigned char)esc;
                break;
            }
        }
        if (out && cap > 0 && w + 1 < cap) {
            out[w++] = (char)c;
        }
    }
    if (*p != '"') {
        return NULL;
    }
    if (out && cap > 0) {
        out[w] = '\0';
    }
    return p + 1;
}

static const char *json_skip_value(const char *p) {
    p = json_skip_ws(p);
    if (*p == '"') {
        return json_parse_string(p, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        char open = *p++;
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = json_parse_string(p, NULL, 0);
                if (!p) return NULL;
                continue;
            }
            if (*p == open) {
                ++depth;
            } else if (*p == close) {
                --depth;
            }
            ++p;
        }
        return (depth == 0) ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        ++p;
    }
    return p;
}

static bool json_parse_int(const char *p, int *out) {
    p = json_skip_ws(p);
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return false;
    *out = (int)v;
    return true;
}

static bool json_parse_double(const char *p, double *out) {
    p = json_skip_ws(p);
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return false;
    *out = v;
    return true;
}

static bool json_parse_bool(const char *p, bool *out) {
    p = json_skip_ws(p);
    if (strncmp(p, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool json_parse_int_pair(const char *p, int *a_out, int *b_out) {
    p = json_skip_ws(p);
    if (*p != '[') return false;
    ++p;
    int a = 0, b = 0;
    if (!json_parse_int(p, &a)) return false;
    p = json_skip_value(p);
    if (!p) return false;
    p = json_skip_ws(p);
    if (*p != ',') return false;
    ++p;
    if (!json_parse_int(p, &b)) return false;
    *a_out = a;
    *b_out = b;
    return true;
}

/* Extract top-level "id" integer from a small object like {"id": 1, "name": "1"} */
static bool json_parse_object_id(const char *p, int *id_out) {
    p = json_skip_ws(p);
    if (*p != '{') return false;
    ++p;
    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') return false;
        char key[64];
        p = json_parse_string(p, key, sizeof(key));
        if (!p) return false;
        p = json_skip_ws(p);
        if (*p != ':') return false;
        ++p;
        p = json_skip_ws(p);
        if (strcmp(key, "id") == 0) {
            return json_parse_int(p, id_out);
        }
        p = json_skip_value(p);
        if (!p) return false;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return false;
}

/* ---------- Monitor & Client Parsing ---------- */

typedef struct {
    int id;
    char name[64];
    int x;
    int y;
    int width;
    int height;
    double scale;
    int transform;
    bool focused;
    int active_workspace_id;
    int special_workspace_id;
} hypr_monitor_t;

static const char *parse_monitor_obj(const char *p, hypr_monitor_t *m) {
    memset(m, 0, sizeof(*m));
    m->scale = 1.0;

    p = json_skip_ws(p);
    if (*p != '{') return NULL;
    ++p;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') return p + 1;

        char key[64];
        p = json_parse_string(p, key, sizeof(key));
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        ++p;
        p = json_skip_ws(p);

        if (strcmp(key, "id") == 0) {
            (void)json_parse_int(p, &m->id);
        } else if (strcmp(key, "name") == 0) {
            (void)json_parse_string(p, m->name, sizeof(m->name));
        } else if (strcmp(key, "x") == 0) {
            (void)json_parse_int(p, &m->x);
        } else if (strcmp(key, "y") == 0) {
            (void)json_parse_int(p, &m->y);
        } else if (strcmp(key, "width") == 0) {
            (void)json_parse_int(p, &m->width);
        } else if (strcmp(key, "height") == 0) {
            (void)json_parse_int(p, &m->height);
        } else if (strcmp(key, "scale") == 0) {
            (void)json_parse_double(p, &m->scale);
        } else if (strcmp(key, "transform") == 0) {
            (void)json_parse_int(p, &m->transform);
        } else if (strcmp(key, "focused") == 0) {
            (void)json_parse_bool(p, &m->focused);
        } else if (strcmp(key, "activeWorkspace") == 0) {
            (void)json_parse_object_id(p, &m->active_workspace_id);
        } else if (strcmp(key, "specialWorkspace") == 0) {
            (void)json_parse_object_id(p, &m->special_workspace_id);
        }

        p = json_skip_value(p);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return NULL;
}

static bool select_monitor(const char *json, const char *display_id, hypr_monitor_t *out) {
    const char *p = json_skip_ws(json);
    if (*p != '[') return false;
    ++p;

    bool have_first = false;
    hypr_monitor_t first;
    bool have_focused = false;
    hypr_monitor_t focused;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;

        hypr_monitor_t m;
        p = parse_monitor_obj(p, &m);
        if (!p) break;

        if (!have_first) {
            first = m;
            have_first = true;
        }
        if (m.focused && !have_focused) {
            focused = m;
            have_focused = true;
        }

        if (display_id && display_id[0] != '\0') {
            char id_str[32];
            snprintf(id_str, sizeof(id_str), "%d", m.id);
            if (strcmp(m.name, display_id) == 0 || strcmp(id_str, display_id) == 0) {
                *out = m;
                return true;
            }
        }

        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }

    if (have_focused) {
        *out = focused;
        return true;
    }
    if (have_first) {
        *out = first;
        return true;
    }
    return false;
}

static void monitor_logical_size(const hypr_monitor_t *mon, double *out_w, double *out_h) {
    const double scale = (mon->scale > 0.05) ? mon->scale : 1.0;
    const bool rotated = (mon->transform & 1) != 0;
    *out_w = (double)(rotated ? mon->height : mon->width) / scale;
    *out_h = (double)(rotated ? mon->width : mon->height) / scale;
}

typedef struct {
    char address[64];
    int monitor_id;
    int x, y;
    int w, h;
    int workspace_id;
    bool mapped;
    bool hidden;
    bool floating;
    bool pinned;
    int fullscreen;
    int focus_history_id;
    int pid;
    char cls[128];
    char title[PATH_MAX];
} hypr_client_t;

static const char *parse_client_obj(const char *p, hypr_client_t *c) {
    memset(c, 0, sizeof(*c));
    c->monitor_id = -1;
    c->focus_history_id = INT_MAX;

    p = json_skip_ws(p);
    if (*p != '{') return NULL;
    ++p;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') return p + 1;

        char key[64];
        p = json_parse_string(p, key, sizeof(key));
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        ++p;
        p = json_skip_ws(p);

        if (strcmp(key, "address") == 0) {
            (void)json_parse_string(p, c->address, sizeof(c->address));
        } else if (strcmp(key, "monitor") == 0) {
            (void)json_parse_int(p, &c->monitor_id);
        } else if (strcmp(key, "at") == 0) {
            (void)json_parse_int_pair(p, &c->x, &c->y);
        } else if (strcmp(key, "size") == 0) {
            (void)json_parse_int_pair(p, &c->w, &c->h);
        } else if (strcmp(key, "workspace") == 0) {
            (void)json_parse_object_id(p, &c->workspace_id);
        } else if (strcmp(key, "mapped") == 0) {
            (void)json_parse_bool(p, &c->mapped);
        } else if (strcmp(key, "hidden") == 0) {
            (void)json_parse_bool(p, &c->hidden);
        } else if (strcmp(key, "floating") == 0) {
            (void)json_parse_bool(p, &c->floating);
        } else if (strcmp(key, "pinned") == 0) {
            (void)json_parse_bool(p, &c->pinned);
        } else if (strcmp(key, "fullscreen") == 0) {
            int fs_int = 0;
            bool fs_bool = false;
            if (json_parse_int(p, &fs_int)) {
                c->fullscreen = fs_int;
            } else if (json_parse_bool(p, &fs_bool)) {
                c->fullscreen = fs_bool ? 1 : 0;
            }
        } else if (strcmp(key, "focusHistoryID") == 0) {
            (void)json_parse_int(p, &c->focus_history_id);
        } else if (strcmp(key, "pid") == 0) {
            (void)json_parse_int(p, &c->pid);
        } else if (strcmp(key, "class") == 0) {
            (void)json_parse_string(p, c->cls, sizeof(c->cls));
        } else if (strcmp(key, "title") == 0) {
            (void)json_parse_string(p, c->title, sizeof(c->title));
        }

        p = json_skip_value(p);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return NULL;
}

typedef struct {
    int ws_ids[32];
    size_t ws_n;
    int sp_ids[32];
    size_t sp_n;
} hypr_visible_ws_t;

static void collect_visible_workspaces(const char *monitors_json, hypr_visible_ws_t *out) {
    memset(out, 0, sizeof(*out));
    if (!monitors_json) return;
    const char *p = json_skip_ws(monitors_json);
    if (*p != '[') return;
    ++p;
    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;
        hypr_monitor_t m;
        p = parse_monitor_obj(p, &m);
        if (!p) break;
        if (m.active_workspace_id != 0 && out->ws_n < 32) {
            out->ws_ids[out->ws_n++] = m.active_workspace_id;
        }
        if (m.special_workspace_id != 0 && out->sp_n < 32) {
            out->sp_ids[out->sp_n++] = m.special_workspace_id;
        }
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
}

static bool ws_in_list(int ws_id, const int *list, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (list[i] == ws_id) return true;
    }
    return false;
}

static bool client_visible_on_monitor(const hypr_client_t *c, const hypr_monitor_t *mon,
                                      const hypr_visible_ws_t *vis) {
    if (!c->mapped || c->hidden || c->w <= 0 || c->h <= 0) {
        return false;
    }
    if (c->pinned) {
        return true;
    }
    if (c->floating && vis) {
        if (ws_in_list(c->workspace_id, vis->sp_ids, vis->sp_n) ||
            ws_in_list(c->workspace_id, vis->ws_ids, vis->ws_n)) {
            return true;
        }
    }
    if (mon->special_workspace_id != 0 && c->workspace_id == mon->special_workspace_id) {
        return true;
    }
    return c->workspace_id == mon->active_workspace_id;
}

static int client_z_rank(const hypr_client_t *c, const hypr_monitor_t *mon,
                         const hypr_visible_ws_t *vis) {
    if (c->pinned) return 6;
    if ((mon->special_workspace_id != 0 && c->workspace_id == mon->special_workspace_id) ||
        (c->floating && vis && ws_in_list(c->workspace_id, vis->sp_ids, vis->sp_n))) {
        if (c->fullscreen != 0) return 5;
        return c->floating ? 4 : 3;
    }
    if (c->fullscreen != 0) return 2;
    return c->floating ? 1 : 0;
}

static bool find_client_by_address(const char *json, const char *address, hypr_client_t *out) {
    if (!address || !address[0]) return false;
    const char *p = json_skip_ws(json);
    if (*p != '[') return false;
    ++p;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;

        hypr_client_t c;
        p = parse_client_obj(p, &c);
        if (!p) break;

        if (c.address[0] != '\0' && strcmp(c.address, address) == 0) {
            *out = c;
            return true;
        }

        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return false;
}

static bool has_ambiguous_occluder(const char *json, const hypr_monitor_t *mon,
                                   const hypr_visible_ws_t *vis,
                                   const hypr_client_t *target,
                                   double px, double py) {
    const int target_rank = client_z_rank(target, mon, vis);
    const char *p = json_skip_ws(json);
    if (*p != '[') return false;
    ++p;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;

        hypr_client_t c;
        p = parse_client_obj(p, &c);
        if (!p) break;

        if (client_visible_on_monitor(&c, mon, vis) &&
            (c.address[0] == '\0' || strcmp(c.address, target->address) != 0) &&
            px >= (double)c.x && px < (double)(c.x + c.w) &&
            py >= (double)c.y && py < (double)(c.y + c.h)) {
            int other_rank = client_z_rank(&c, mon, vis);
            if (other_rank >= target_rank || (target->fullscreen != 0 && c.floating)) {
                return true;
            }
        }

        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return false;
}

static bool find_monitor_containing_point(const char *monitors_json, int px, int py,
                                          hypr_monitor_t *out) {
    if (!monitors_json) return false;
    const char *p = json_skip_ws(monitors_json);
    if (*p != '[') return false;
    ++p;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;

        hypr_monitor_t m;
        p = parse_monitor_obj(p, &m);
        if (!p) break;

        double lw = 0.0, lh = 0.0;
        monitor_logical_size(&m, &lw, &lh);
        const int mon_lw = (int)llround(lw);
        const int mon_lh = (int)llround(lh);
        if (mon_lw > 0 && mon_lh > 0 &&
            px >= m.x && px < m.x + mon_lw &&
            py >= m.y && py < m.y + mon_lh) {
            *out = m;
            return true;
        }

        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return false;
}

static bool hit_test_clients(const char *json, const hypr_monitor_t *mon,
                             const hypr_visible_ws_t *vis,
                             double px, double py,
                             hypr_client_t *best_out) {
    const char *p = json_skip_ws(json);
    if (*p != '[') return false;
    ++p;

    bool found = false;
    hypr_client_t best;

    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') break;

        hypr_client_t c;
        p = parse_client_obj(p, &c);
        if (!p) break;

        if (client_visible_on_monitor(&c, mon, vis) &&
            px >= (double)c.x && px < (double)(c.x + c.w) &&
            py >= (double)c.y && py < (double)(c.y + c.h)) {
            if (!found) {
                best = c;
                found = true;
            } else {
                int r_new = client_z_rank(&c, mon, vis);
                int r_old = client_z_rank(&best, mon, vis);
                if (r_new > r_old ||
                    (r_new == r_old && c.focus_history_id < best.focus_history_id)) {
                    best = c;
                }
            }
        }

        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }

    if (found) {
        *best_out = best;
    }
    return found;
}

/* ---------- Terminal / File-Manager CWD Probing via /proc ---------- */

static bool eq_case_insensitive(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static const char *file_manager_display_name(const char *cls) {
    if (!cls || !cls[0]) return NULL;
    static const struct {
        const char *cls;
        const char *label;
    } k_fms[] = {
        { "folio",              "Folio" },
        { "org.gnome.Nautilus", "Files" },
        { "nautilus",           "Files" },
        { "dolphin",            "Dolphin" },
        { "org.kde.dolphin",    "Dolphin" },
        { "thunar",             "Thunar" },
        { "pcmanfm",            "PCManFM" },
        { "pcmanfm-qt",         "PCManFM" },
        { "nemo",               "Nemo" },
    };
    for (size_t i = 0; i < sizeof(k_fms) / sizeof(k_fms[0]); ++i) {
        if (eq_case_insensitive(cls, k_fms[i].cls)) {
            return k_fms[i].label;
        }
    }
    return NULL;
}

static bool is_terminal_app(const char *cls) {
    if (!cls || !cls[0]) return false;
    static const char *const k_terms[] = {
        "foot",
        "footclient",
        "ghostty",
        "com.mitchellh.ghostty",
        "alacritty",
        "kitty",
        "wezterm",
        "org.wezfurlong.wezterm",
    };
    for (size_t i = 0; i < sizeof(k_terms) / sizeof(k_terms[0]); ++i) {
        if (eq_case_insensitive(cls, k_terms[i])) {
            return true;
        }
    }
    return false;
}

static bool validate_dir_under_home(const char *raw_path, const char *home_real,
                                    char *resolved_out, size_t cap) {
    if (!raw_path || !raw_path[0] || !home_real || !home_real[0]) {
        return false;
    }
    char real_buf[PATH_MAX];
    if (!realpath(raw_path, real_buf)) {
        return false;
    }
    struct stat st;
    if (stat(real_buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    const size_t hlen = strlen(home_real);
    if (strncmp(real_buf, home_real, hlen) != 0) {
        return false;
    }
    if (real_buf[hlen] != '\0' && real_buf[hlen] != '/') {
        return false;
    }
    if (strlen(real_buf) >= cap) {
        return false;
    }
    snprintf(resolved_out, cap, "%s", real_buf);
    return true;
}

static bool read_proc_cwd(int pid, const char *home_real, char *out, size_t cap) {
    if (pid <= 0) return false;
    char link_path[64];
    char target[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "/proc/%d/cwd", pid);
    ssize_t n = readlink(link_path, target, sizeof(target) - 1);
    if (n <= 0) {
        return false;
    }
    target[n] = '\0';
    return validate_dir_under_home(target, home_real, out, cap);
}

static bool find_child_shell_cwd(int pid, int depth, const char *home_real,
                                 char *out, size_t cap) {
    if (pid <= 0 || depth > 2) {
        return false;
    }

    char task_dir_path[64];
    snprintf(task_dir_path, sizeof(task_dir_path), "/proc/%d/task", pid);
    DIR *dir = opendir(task_dir_path);
    if (!dir) {
        return false;
    }

    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            continue;
        }
        char children_path[128];
        snprintf(children_path, sizeof(children_path), "/proc/%d/task/%.32s/children",
                 pid, ent->d_name);
        FILE *f = fopen(children_path, "r");
        if (!f) continue;

        int child_pid = 0;
        while (fscanf(f, "%d", &child_pid) == 1) {
            if (child_pid <= 0 || child_pid == pid) continue;
            /* Prefer deeper child (e.g. shell -> foreground child) if valid */
            if (depth < 2 && find_child_shell_cwd(child_pid, depth + 1, home_real, out, cap)) {
                found = true;
                break;
            }
            if (read_proc_cwd(child_pid, home_real, out, cap)) {
                found = true;
                break;
            }
        }
        fclose(f);
        if (found) break;
    }

    closedir(dir);
    return found;
}

static void extract_folder_label(const char *path, const char *home_real,
                                 char *label_out, size_t cap) {
    if (home_real && strcmp(path, home_real) == 0) {
        snprintf(label_out, cap, "%s", "Home");
        return;
    }
    const char *slash = strrchr(path, '/');
    if (slash && slash[1] != '\0') {
        snprintf(label_out, cap, "%s", slash + 1);
    } else {
        snprintf(label_out, cap, "%s", path);
    }
}

int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id,
                         tr_drop_target_t *out) {
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->kind = TR_DROP_KIND_DEFAULT;

    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    char *monitors_json = run_hyprctl_json("monitors");
    if (!monitors_json) {
        return -1;
    }

    hypr_monitor_t mon = {0};
    hypr_visible_ws_t vis;
    collect_visible_workspaces(monitors_json, &vis);
    const bool have_mon = select_monitor(monitors_json, display_id, &mon);
    free(monitors_json);
    if (!have_mon) {
        return 0;
    }

    char *clients_json = run_hyprctl_json("clients");
    if (!clients_json) {
        return -1;
    }

    double logical_w = 0.0, logical_h = 0.0;
    monitor_logical_size(&mon, &logical_w, &logical_h);
    const double px = (double)mon.x + norm_x * logical_w;
    const double py = (double)mon.y + norm_y * logical_h;

    hypr_client_t hit;
    const bool matched = hit_test_clients(clients_json, &mon, &vis, px, py, &hit);
    const bool ambiguous = matched && has_ambiguous_occluder(clients_json, &mon, &vis, &hit, px, py);
    free(clients_json);

    if (!matched) {
        return 0;
    }

    const char *app_name = hit.cls[0] ? hit.cls : hit.title;
    snprintf(out->app_name, sizeof(out->app_name), "%s", app_name);

    const char *fm_label = file_manager_display_name(hit.cls);
    if (fm_label) {
        out->kind = TR_DROP_KIND_APP;
        snprintf(out->label, sizeof(out->label), "%s", fm_label);
        if (hit.address[0] != '\0' && hit.w > 0 && hit.h > 0) {
            int rel_x = (int)floor(px) - hit.x;
            int rel_y = (int)floor(py) - hit.y;
            if (rel_x < 0) rel_x = 0;
            if (rel_x >= hit.w) rel_x = hit.w - 1;
            if (rel_y < 0) rel_y = 0;
            if (rel_y >= hit.h) rel_y = hit.h - 1;
            out->track_window = true;
            snprintf(out->window_id, sizeof(out->window_id), "%s", hit.address);
            out->rel_x = rel_x;
            out->rel_y = rel_y;
            out->win_w = hit.w;
            out->win_h = hit.h;
        }
        return 0;
    }

    if (!ambiguous && is_terminal_app(hit.cls) && hit.pid > 0) {
        const char *home_env = getenv("HOME");
        char home_real[PATH_MAX];
        if (home_env && realpath(home_env, home_real) != NULL) {
            char dir_path[sizeof(out->path)];
            bool resolved = find_child_shell_cwd(hit.pid, 0, home_real, dir_path, sizeof(dir_path)) ||
                            read_proc_cwd(hit.pid, home_real, dir_path, sizeof(dir_path));
            if (resolved) {
                out->kind = TR_DROP_KIND_FOLDER;
                snprintf(out->path, sizeof(out->path), "%s", dir_path);
                extract_folder_label(dir_path, home_real, out->label, sizeof(out->label));
                return 0;
            }
        }
    }

    out->kind = TR_DROP_KIND_APP;
    snprintf(out->label, sizeof(out->label), "%s", hit.title[0] ? hit.title : app_name);
    return 0;
}

int tr_drop_target_resolve_tracked_window(const char *window_id,
                                          int rel_x, int rel_y,
                                          int orig_w, int orig_h,
                                          double *out_nx, double *out_ny,
                                          char *out_display, size_t out_display_cap) {
    if (!window_id || !window_id[0] || !out_nx || !out_ny ||
        orig_w <= 0 || orig_h <= 0 ||
        rel_x < 0 || rel_x >= orig_w || rel_y < 0 || rel_y >= orig_h) {
        return -1;
    }

    char *monitors_json = run_hyprctl_json("monitors");
    if (!monitors_json) {
        return -1;
    }
    char *clients_json = run_hyprctl_json("clients");
    if (!clients_json) {
        free(monitors_json);
        return -1;
    }

    int rc = -1;
    hypr_visible_ws_t vis;
    collect_visible_workspaces(monitors_json, &vis);
    hypr_client_t target;
    if (find_client_by_address(clients_json, window_id, &target)) {
        const int raw_x = target.x + rel_x;
        const int raw_y = target.y + rel_y;
        hypr_monitor_t mon;
        if (find_monitor_containing_point(monitors_json, raw_x, raw_y, &mon) &&
            client_visible_on_monitor(&target, &mon, &vis) &&
            (mon.special_workspace_id == 0 || target.pinned ||
             target.workspace_id == mon.special_workspace_id) &&
            target.w == orig_w && target.h == orig_h) {
            double logical_w = 0.0, logical_h = 0.0;
            monitor_logical_size(&mon, &logical_w, &logical_h);
            const int mon_lw = (int)llround(logical_w);
            const int mon_lh = (int)llround(logical_h);
            int lx = raw_x - mon.x;
            int ly = raw_y - mon.y;
            if (mon_lw >= 16 && mon_lh >= 16 &&
                lx >= 0 && lx < mon_lw &&
                ly >= 0 && ly < mon_lh) {
                const int dnd_inset = 4;
                if (lx < dnd_inset) lx = dnd_inset;
                if (ly < dnd_inset) ly = dnd_inset;
                if (lx > mon_lw - dnd_inset - 1) lx = mon_lw - dnd_inset - 1;
                if (ly > mon_lh - dnd_inset - 1) ly = mon_lh - dnd_inset - 1;
                const int deliv_x = mon.x + lx;
                const int deliv_y = mon.y + ly;
                if (deliv_x >= target.x && deliv_x < target.x + target.w &&
                    deliv_y >= target.y && deliv_y < target.y + target.h &&
                    !has_ambiguous_occluder(clients_json, &mon, &vis, &target,
                                            (double)deliv_x, (double)deliv_y)) {
                    double nx = (double)lx / (double)mon_lw;
                    double ny = (double)ly / (double)mon_lh;
                    if (nx < 0.0) nx = 0.0;
                    if (nx > 1.0) nx = 1.0;
                    if (ny < 0.0) ny = 0.0;
                    if (ny > 1.0) ny = 1.0;
                    *out_nx = nx;
                    *out_ny = ny;
                    if (out_display && out_display_cap > 0) {
                        snprintf(out_display, out_display_cap, "%s", mon.name);
                    }
                    rc = 0;
                }
            }
        }
    }

    free(clients_json);
    free(monitors_json);
    return rc;
}
