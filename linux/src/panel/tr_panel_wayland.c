#include "tr_panel_internal.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wayland-client.h>

static volatile sig_atomic_t g_panel_stop = 0;

static void on_panel_signal(int sig) {
    (void)sig;
    g_panel_stop = 1;
}

static void shm_buf_destroy(tr_shm_buf_t *b) {
    if (b->buffer) {
        wl_buffer_destroy(b->buffer);
        b->buffer = NULL;
    }
    if (b->data && b->size > 0) {
        munmap(b->data, b->size);
        b->data = NULL;
        b->size = 0;
    }
    b->phys_w = 0;
    b->phys_h = 0;
    b->busy = false;
}

static void on_buffer_release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    tr_shm_buf_t *b = (tr_shm_buf_t *)data;
    b->busy = false;
}

static const struct wl_buffer_listener g_buffer_listener = {
    .release = on_buffer_release,
};

static int create_shm_fd(size_t size) {
    int fd = -1;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "tailremote-panel", 1U /* MFD_CLOEXEC */);
#endif
    if (fd < 0) {
        char name[64];
        snprintf(name, sizeof(name), "/tailremote-panel-%d-%ld", (int)getpid(), (long)tr_panel_monotonic_ms());
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            shm_unlink(name);
            int flags = fcntl(fd, F_GETFD, 0);
            if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool shm_buf_ensure(tr_wl_panel_t *p, tr_shm_buf_t *b, int phys_w, int phys_h) {
    if (b->buffer && b->phys_w == phys_w && b->phys_h == phys_h) {
        return true;
    }
    shm_buf_destroy(b);

    int stride = phys_w * 4;
    size_t size = (size_t)stride * (size_t)phys_h;
    int fd = create_shm_fd(size);
    if (fd < 0) return false;

    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return false;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(p->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(mem, size);
        return false;
    }

    b->buffer = wl_shm_pool_create_buffer(pool, 0, phys_w, phys_h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!b->buffer) {
        munmap(mem, size);
        return false;
    }

    wl_buffer_add_listener(b->buffer, &g_buffer_listener, b);
    b->data = (uint8_t *)mem;
    b->size = size;
    b->phys_w = phys_w;
    b->phys_h = phys_h;
    b->busy = false;
    return true;
}

static void rearm_theme_watch(tr_wl_panel_t *p) {
    if (p->inotify_fd < 0 || !p->config_base[0]) return;
    if (p->wd_theme >= 0) {
        inotify_rm_watch(p->inotify_fd, p->wd_theme);
        p->wd_theme = -1;
    }
    char theme_dir[PATH_MAX];
    snprintf(theme_dir, sizeof(theme_dir), "%s/omarchy/current/theme", p->config_base);
    p->wd_theme = inotify_add_watch(
        p->inotify_fd, theme_dir,
        IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE_SELF | IN_MOVE_SELF);
}

static void rearm_current_watch(tr_wl_panel_t *p) {
    if (p->inotify_fd < 0 || !p->config_base[0]) return;
    if (p->wd_current >= 0) {
        inotify_rm_watch(p->inotify_fd, p->wd_current);
        p->wd_current = -1;
    }
    char current_dir[PATH_MAX];
    snprintf(current_dir, sizeof(current_dir), "%s/omarchy/current", p->config_base);
    p->wd_current = inotify_add_watch(
        p->inotify_fd, current_dir,
        IN_CREATE | IN_MOVED_TO | IN_MODIFY | IN_ATTRIB | IN_DELETE);
}

static void init_omarchy_watch(tr_wl_panel_t *p) {
    p->inotify_fd = -1;
    p->wd_current = -1;
    p->wd_theme = -1;

    if (!tr_omarchy_resolve_base(p->config_base, sizeof(p->config_base))) {
        return;
    }

    p->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (p->inotify_fd < 0) return;

    rearm_current_watch(p);
    rearm_theme_watch(p);
}

static void handle_omarchy_inotify(tr_wl_panel_t *p) {
    if (p->inotify_fd < 0) return;
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool changed = false;
    for (;;) {
        ssize_t n = read(p->inotify_fd, buf, sizeof(buf));
        if (n <= 0) break;
        changed = true;
    }
    if (!changed) return;

    char resolved_base[PATH_MAX];
    if (tr_omarchy_resolve_base(resolved_base, sizeof(resolved_base)) &&
        strcmp(resolved_base, p->config_base) != 0) {
        snprintf(p->config_base, sizeof(p->config_base), "%s", resolved_base);
        rearm_current_watch(p);
    }
    rearm_theme_watch(p);
    tr_omarchy_theme_t next;
    memset(&next, 0, sizeof(next));
    if (p->cfg.theme_path && p->cfg.theme_path[0]) {
        (void)tr_omarchy_read_theme_file(p->cfg.theme_path, NULL, &next);
    } else {
        (void)tr_omarchy_read_theme(&next);
    }
    p->theme = next;
    tr_panel_build_palette(&p->theme, &p->pal);
    p->dirty = true;
}

static void draw_and_commit(tr_wl_panel_t *p) {
    if (!p->configured || !p->surface || !p->shm) return;

    int phys_w = p->width * p->scale;
    int phys_h = p->height * p->scale;
    tr_shm_buf_t *slot = !p->bufs[0].busy ? &p->bufs[0]
                       : !p->bufs[1].busy ? &p->bufs[1]
                                          : NULL;
    if (!slot) {
        /* Both buffers are busy; keep dirty=true until wl_buffer.release. */
        return;
    }
    if (!shm_buf_ensure(p, slot, phys_w, phys_h)) {
        return;
    }

    cairo_surface_t *surf = p->gfx.image_surface_create_for_data(
        slot->data, TR_CAIRO_FORMAT_ARGB32, phys_w, phys_h, phys_w * 4);
    if (!surf) return;

    cairo_t *cr = p->gfx.create(surf);
    if (!cr) {
        p->gfx.surface_destroy(surf);
        return;
    }

    tr_panel_render(&p->gfx, cr, p->scale, &p->layout, &p->pal, &p->state,
                    p->scroll_y, p->hovered, p->pressed, tr_panel_monotonic_ms());
    p->gfx.surface_flush(surf);
    p->gfx.destroy(cr);
    p->gfx.surface_destroy(surf);

    slot->busy = true;
    wl_surface_set_buffer_scale(p->surface, p->scale);
    wl_surface_attach(p->surface, slot->buffer, 0, 0);
    wl_surface_damage(p->surface, 0, 0, p->width, p->height);
    wl_surface_commit(p->surface);
    p->dirty = false;
}

typedef struct {
    tr_wl_panel_t *panel;
    uint16_t host_port;
    bool fuzz_mode;
} tr_refresh_job_t;

static void *refresh_worker_main(void *arg) {
    tr_refresh_job_t *job = (tr_refresh_job_t *)arg;
    tr_wl_panel_t *p = job->panel;

    tr_panel_state_t *snap = (tr_panel_state_t *)calloc(1, sizeof(*snap));
    if (snap) {
        tr_panel_refresh_live_state(snap, job->host_port, job->fuzz_mode);
    }

    if (p->refresh_mu_init) {
        pthread_mutex_lock(&p->refresh_mu);
        free(p->refresh_result);
        p->refresh_result = snap;
        p->refresh_done = true;
        pthread_mutex_unlock(&p->refresh_mu);
    } else {
        free(snap);
    }

    if (p->wake_evfd >= 0) {
        uint64_t one = 1;
        ssize_t wr = write(p->wake_evfd, &one, sizeof(one));
        (void)wr;
    }

    free(job);
    return NULL;
}

void tr_panel_invalidate_refresh(tr_wl_panel_t *p) {
    if (!p) return;
    p->refresh_gen++;
    if (p->refresh_thread_active) {
        p->refresh_queued = true;
    }
}

void tr_panel_start_refresh_async(tr_wl_panel_t *p) {
    if (!p || !p->refresh_mu_init) return;
    if (p->refresh_thread_active) {
        p->refresh_queued = true;
        return;
    }
    tr_refresh_job_t *job = (tr_refresh_job_t *)calloc(1, sizeof(*job));
    if (!job) return;
    job->panel = p;
    job->host_port = p->cfg.host_port;
    job->fuzz_mode = (p->cfg.fuzz_steps > 0);
    p->refresh_start_gen = p->refresh_gen;

    pthread_mutex_lock(&p->refresh_mu);
    p->refresh_done = false;
    pthread_mutex_unlock(&p->refresh_mu);

    if (pthread_create(&p->refresh_thread, NULL, refresh_worker_main, job) == 0) {
        p->refresh_thread_active = true;
    } else {
        free(job);
    }
}

void tr_panel_poll_refresh_result(tr_wl_panel_t *p) {
    if (!p || !p->refresh_thread_active || !p->refresh_mu_init) return;

    bool done = false;
    tr_panel_state_t *snap = NULL;
    pthread_mutex_lock(&p->refresh_mu);
    if (p->refresh_done) {
        done = true;
        snap = p->refresh_result;
        p->refresh_result = NULL;
        p->refresh_done = false;
    }
    pthread_mutex_unlock(&p->refresh_mu);
    if (!done) return;

    pthread_join(p->refresh_thread, NULL);
    p->refresh_thread_active = false;

    if (snap) {
        if (p->refresh_start_gen == p->refresh_gen) {
            tr_panel_merge_live_state(&p->state, snap);
            tr_panel_relayout(p);
        }
        free(snap);
    }
    p->last_refresh_ms = tr_panel_monotonic_ms();
    if (p->refresh_queued) {
        p->refresh_queued = false;
        tr_panel_start_refresh_async(p);
    }
}

void tr_panel_cleanup_refresh(tr_wl_panel_t *p) {
    if (!p) return;
    if (p->refresh_thread_active) {
        pthread_join(p->refresh_thread, NULL);
        p->refresh_thread_active = false;
    }
    if (p->refresh_mu_init) {
        pthread_mutex_lock(&p->refresh_mu);
        free(p->refresh_result);
        p->refresh_result = NULL;
        p->refresh_done = false;
        pthread_mutex_unlock(&p->refresh_mu);
        pthread_mutex_destroy(&p->refresh_mu);
        p->refresh_mu_init = false;
    }
    p->refresh_queued = false;
}

int tr_panel_run(const tr_panel_config_t *cfg) {
    tr_wl_panel_t p;
    memset(&p, 0, sizeof(p));
    if (cfg) p.cfg = *cfg;
    p.width = TR_PANEL_DEFAULT_W;
    p.height = TR_PANEL_DEFAULT_H;
    p.scale = 1;
    p.running = true;
    p.inotify_fd = -1;
    p.wake_evfd = -1;
    p.wd_current = -1;
    p.wd_theme = -1;

    if (!tr_panel_gfx_load(&p.gfx)) {
        fprintf(stderr, "TailRemote Hub UI requires libcairo.so.2 (install cairo + pango).\n");
        return 1;
    }

    p.display = wl_display_connect(NULL);
    if (!p.display) {
        fprintf(stderr, "Could not connect to Wayland display (is WAYLAND_DISPLAY set?).\n");
        tr_panel_gfx_unload(&p.gfx);
        return 1;
    }

    p.registry = wl_display_get_registry(p.display);
    wl_registry_add_listener(p.registry, &tr_panel_registry_listener, &p);
    wl_display_roundtrip(p.display);
    wl_display_roundtrip(p.display); /* receive wl_output scale + wl_seat caps */

    if (!p.compositor || !p.shm || !p.wm_base) {
        fprintf(stderr, "Wayland compositor missing required globals (compositor/shm/xdg_wm_base).\n");
        goto cleanup;
    }

    /* Load initial theme + state */
    if (p.cfg.theme_path && p.cfg.theme_path[0]) {
        (void)tr_omarchy_read_theme_file(p.cfg.theme_path, NULL, &p.theme);
    } else {
        (void)tr_omarchy_read_theme(&p.theme);
    }
    tr_panel_build_palette(&p.theme, &p.pal);
    p.state.has_ai_cli = tr_omarchy_detect_ai_cli(p.state.ai_cli_name, sizeof(p.state.ai_cli_name));
    if (p.cfg.fuzz_steps == 0 && tr_settings_load_share_tab_is_direct()) {
        p.state.share_tab = TR_TAB_DIRECT;
    }
    p.wake_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (pthread_mutex_init(&p.wake_mu, NULL) == 0) {
        p.wake_mu_init = true;
    }
    if (pthread_mutex_init(&p.update_mu, NULL) == 0) {
        p.update_mu_init = true;
    }
    if (pthread_mutex_init(&p.refresh_mu, NULL) == 0) {
        p.refresh_mu_init = true;
    }
    const char *no_probe_env = getenv("TAILREMOTE_PANEL_NO_PEER_PROBE");
    bool enable_peer_probe = (p.cfg.fuzz_steps == 0) && (!no_probe_env || no_probe_env[0] == '\0');
    if (enable_peer_probe) {
        if (pthread_mutex_init(&p.probe_mu, NULL) == 0) {
            p.probe_mu_init = true;
        }
        atomic_init(&p.probe_stop, false);
        p.state.peers_scanning = true;
        p.next_probe_ms = tr_panel_monotonic_ms();
    }
    if (p.cfg.fuzz_steps > 0) {
        tr_panel_refresh_live_state(&p.state, p.cfg.host_port, true);
    } else {
        tr_panel_init_state_defaults(&p.state);
    }
    tr_panel_compute_layout(p.width, p.height, &p.state, &p.layout);
    p.last_refresh_ms = tr_panel_monotonic_ms();
    if (p.cfg.fuzz_steps == 0) {
        tr_panel_start_refresh_async(&p);
    }
    init_omarchy_watch(&p);

    if (p.gfx.has_wlcursor) {
        p.cursor_theme = p.gfx.wl_cursor_theme_load(NULL, 24, p.shm);
        p.cursor_surface = wl_compositor_create_surface(p.compositor);
    }

    p.surface = wl_compositor_create_surface(p.compositor);
    wl_surface_add_listener(p.surface, &tr_panel_surface_listener, &p);

    p.xdg_surface = xdg_wm_base_get_xdg_surface(p.wm_base, p.surface);
    xdg_surface_add_listener(p.xdg_surface, &tr_panel_xdg_surface_listener, &p);

    p.xdg_toplevel = xdg_surface_get_toplevel(p.xdg_surface);
    xdg_toplevel_add_listener(p.xdg_toplevel, &tr_panel_xdg_toplevel_listener, &p);
    xdg_toplevel_set_title(p.xdg_toplevel, "TailRemote");
    xdg_toplevel_set_app_id(p.xdg_toplevel, "tailremote");
    xdg_toplevel_set_min_size(p.xdg_toplevel, TR_PANEL_MIN_W, TR_PANEL_MIN_H);
    xdg_toplevel_set_max_size(p.xdg_toplevel, TR_PANEL_MAX_W, TR_PANEL_MAX_H);

    wl_surface_commit(p.surface);
    wl_display_flush(p.display);

    g_panel_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_panel_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int wl_fd = wl_display_get_fd(p.display);
    uint64_t fuzz_rng = p.cfg.fuzz_seed ? p.cfg.fuzz_seed : 0x5441494C52454D31ULL;
    int fuzz_done = 0;
    int fuzz_frames = 0;
    const char *trace_env = getenv("TAILREMOTE_PANEL_TRACE_MAPPED");
    bool trace_mapped = (trace_env && trace_env[0] != '\0');

    while (p.running && !g_panel_stop) {
        if (p.cfg.fuzz_steps > 0 && p.configured && !p.dirty) {
            if (fuzz_done >= p.cfg.fuzz_steps) {
                if (wl_display_roundtrip(p.display) < 0 || wl_display_get_error(p.display) != 0) {
                    p.running = false;
                    break;
                }
                printf("[panel-fuzz] PASS seed=%llu steps=%d frames=%d\n",
                       (unsigned long long)p.cfg.fuzz_seed, fuzz_done, fuzz_frames);
                fflush(stdout);
                p.running = false;
                break;
            }
            tr_panel_fuzz_step(&p, &fuzz_rng);
            fuzz_done++;
        }

        int64_t now = tr_panel_monotonic_ms();

        /* Expire copied / toast / peer transient feedback cleanly */
        bool any_active_timer = false;
        if (p.state.copied_until_ms > 0) {
            if (now >= p.state.copied_until_ms) {
                p.state.copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.direct_copied_until_ms > 0) {
            if (now >= p.state.direct_copied_until_ms) {
                p.state.direct_copied_until_ms = 0;
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        if (p.state.toast_until_ms > 0) {
            if (now >= p.state.toast_until_ms) {
                p.state.toast_until_ms = 0;
                p.state.toast_text[0] = '\0';
                p.dirty = true;
            } else {
                any_active_timer = true;
            }
        }
        for (size_t i = 0; i < p.state.peer_count; ++i) {
            tr_panel_peer_t *peer = &p.state.peers[i];
            if (peer->connecting_until_ms > 0) {
                if (now >= peer->connecting_until_ms) {
                    peer->connecting_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->waking_until_ms > 0) {
                if (now >= peer->waking_until_ms) {
                    peer->waking_until_ms = 0;
                    snprintf(peer->wake_feedback, sizeof(peer->wake_feedback), "%s",
                             peer->pending_wake_feedback[0] ? peer->pending_wake_feedback : "Wake signal sent");
                    peer->wake_feedback_is_err = peer->pending_wake_is_err;
                    peer->wake_feedback_until_ms = now + 4000;
                    p.dirty = true;
                    any_active_timer = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->copied_until_ms > 0) {
                if (now >= peer->copied_until_ms) {
                    peer->copied_until_ms = 0;
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
            if (peer->wake_feedback_until_ms > 0) {
                if (now >= peer->wake_feedback_until_ms) {
                    peer->wake_feedback_until_ms = 0;
                    peer->wake_feedback[0] = '\0';
                    p.dirty = true;
                } else {
                    any_active_timer = true;
                }
            }
        }

        /* Harvest async clipboard copy & Wake-on-LAN results (non-blocking) */
        bool any_clip_pending = false;
        tr_panel_poll_pending_clips(&p, now, &any_clip_pending);
        tr_panel_poll_wake_result(&p, now);
        tr_panel_poll_update_result(&p);

        /* Harvest async peer probe results & kick periodic discovery */
        tr_panel_poll_peer_probe_result(&p);
        if (p.cfg.fuzz_steps == 0 && p.configured && !p.probe_thread_active &&
            p.next_probe_ms > 0 && now >= p.next_probe_ms) {
            tr_panel_start_peer_probe_async(&p);
        }

        /* Harvest async live-state refresh & kick periodic refresh every 4s */
        tr_panel_poll_refresh_result(&p);
        if (now - p.last_refresh_ms >= 4000) {
            if (p.cfg.fuzz_steps > 0) {
                tr_panel_refresh_live_state(&p.state, p.cfg.host_port, true);
                tr_panel_relayout(&p);
            } else if (!p.refresh_thread_active) {
                tr_panel_start_refresh_async(&p);
            }
            p.last_refresh_ms = now;
        }

        if (p.dirty && p.configured) {
            draw_and_commit(&p);
            if (!p.dirty) {
                fuzz_frames++;
                if (trace_mapped) {
                    if (wl_display_roundtrip(p.display) < 0 || wl_display_get_error(p.display) != 0) {
                        p.running = false;
                        break;
                    }
                    printf("[panel] mapped\n");
                    fflush(stdout);
                    trace_mapped = false;
                }
            }
        }

        while (wl_display_prepare_read(p.display) != 0) {
            if (wl_display_dispatch_pending(p.display) < 0) {
                p.running = false;
                break;
            }
        }
        if (!p.running) break;

        if (wl_display_flush(p.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(p.display);
            break;
        }

        int timeout_ms = (p.cfg.fuzz_steps > 0 && p.configured) ? 5
                       : (any_clip_pending ? 20
                       : (any_active_timer || p.probe_thread_active || p.wake_thread_active ||
                          p.update_thread_active || p.refresh_thread_active ? 80 : 500));

        struct pollfd pfds[3];
        nfds_t nfds = 1;
        int inotify_idx = -1;
        int wake_idx = -1;
        pfds[0].fd = wl_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (p.inotify_fd >= 0) {
            inotify_idx = (int)nfds;
            pfds[nfds].fd = p.inotify_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (p.wake_evfd >= 0) {
            wake_idx = (int)nfds;
            pfds[nfds].fd = p.wake_evfd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            wl_display_cancel_read(p.display);
            if (errno == EINTR) continue;
            break;
        }

        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_read_events(p.display) < 0) {
                break;
            }
            if (wl_display_dispatch_pending(p.display) < 0) {
                break;
            }
        } else {
            wl_display_cancel_read(p.display);
        }

        if (inotify_idx >= 0 && (pfds[inotify_idx].revents & POLLIN)) {
            handle_omarchy_inotify(&p);
        }
        if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            uint64_t val = 0;
            ssize_t rr = read(p.wake_evfd, &val, sizeof(val));
            (void)rr;
        }
    }

cleanup:
    tr_panel_cleanup_pending_clips(&p);
    tr_panel_cleanup_refresh(&p);
    tr_panel_cleanup_update(&p);
    tr_panel_cleanup_wake(&p);
    if (p.probe_thread_active) {
        atomic_store(&p.probe_stop, true);
        pthread_join(p.probe_thread, NULL);
        p.probe_thread_active = false;
    }
    if (p.probe_mu_init) {
        pthread_mutex_destroy(&p.probe_mu);
        p.probe_mu_init = false;
    }
    if (p.inotify_fd >= 0) close(p.inotify_fd);
    shm_buf_destroy(&p.bufs[0]);
    shm_buf_destroy(&p.bufs[1]);
    if (p.xdg_toplevel) xdg_toplevel_destroy(p.xdg_toplevel);
    if (p.xdg_surface) xdg_surface_destroy(p.xdg_surface);
    if (p.surface) wl_surface_destroy(p.surface);
    if (p.cursor_surface) wl_surface_destroy(p.cursor_surface);
    if (p.cursor_theme && p.gfx.has_wlcursor) p.gfx.wl_cursor_theme_destroy(p.cursor_theme);
    if (p.pointer) wl_pointer_destroy(p.pointer);
    if (p.keyboard) wl_keyboard_destroy(p.keyboard);
    if (p.seat) wl_seat_destroy(p.seat);
    for (size_t i = 0; i < p.output_count; ++i) {
        if (p.outputs[i].output) wl_output_destroy(p.outputs[i].output);
    }
    if (p.wm_base) xdg_wm_base_destroy(p.wm_base);
    if (p.shm) wl_shm_destroy(p.shm);
    if (p.compositor) wl_compositor_destroy(p.compositor);
    if (p.registry) wl_registry_destroy(p.registry);
    if (p.display) wl_display_disconnect(p.display);
    tr_panel_gfx_unload(&p.gfx);
    return 0;
}
