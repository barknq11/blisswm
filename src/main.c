#define _GNU_SOURCE /* waitid, WNOWAIT */
#include <getopt.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/wayland.h>
#include <wlr/backend/x11.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/server.h>

#include <scenefx/render/fx_renderer/fx_renderer.h>

#include "blisswm.h"

struct bliss_server server;
static struct wl_event_source *sigint_source, *sigterm_source;

pid_t spawn(const char *cmd) {
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		/* Children should not inherit our signal setup: the event loop
		 * blocks SIGINT and SIGTERM, and we ignore SIGPIPE */
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	} else if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "fork failed");
	}
	return pid;
}

void quit(void) {
	wl_display_terminate(server.display);
}

/* Reap finished children, except Xwayland, which wlroots waits for itself.
 * A handler rather than SIG_IGN: ignoring SIGCHLD survives exec, and
 * Xwayland then can't wait for the xkbcomp it runs at startup. */
static void handle_sigchld(int sig) {
	int saved = errno;
	siginfo_t info;
	pid_t xwayland_pid = server.xwayland && server.xwayland->server ?
		server.xwayland->server->pid : -1;
	for (;;) {
		info.si_pid = 0;
		if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) != 0 || info.si_pid == 0)
			break;
		if (info.si_pid == xwayland_pid)
			break;
		int status;
		if (waitpid(info.si_pid, &status, 0) == info.si_pid)
			supervise_child_exited(info.si_pid, status);
	}
	errno = saved;
}

static int handle_signal(int sig, void *data) {
	quit();
	return 0;
}

static void gpu_lost(struct wl_listener *listener, void *data) {
	/* The GPU was reset (driver crash, NVIDIA suspend quirks...). Recreate the
	 * renderer instead of dying with the whole session. */
	struct wlr_renderer *old_renderer = server.renderer;
	struct wlr_allocator *old_allocator = server.allocator;
	wlr_log(WLR_ERROR, "GPU reset, recreating renderer");

	server.renderer = fx_renderer_create(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "couldn't recreate renderer");
		exit(1);
	}
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "couldn't recreate allocator");
		exit(1);
	}

	wl_list_remove(&server.gpu_lost.link);
	wl_signal_add(&server.renderer->events.lost, &server.gpu_lost);
	wlr_compositor_set_renderer(server.compositor, server.renderer);

	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		wlr_output_init_render(o->wlr_output, server.allocator, server.renderer);

	wlr_allocator_destroy(old_allocator);
	wlr_renderer_destroy(old_renderer);
}

static void check_nested(struct wlr_backend *backend, void *data) {
	if (wlr_backend_is_wl(backend) || wlr_backend_is_x11(backend))
		*(bool *)data = true;
}

static bool backend_is_nested(struct wlr_backend *backend) {
	bool nested = false;
	if (wlr_backend_is_multi(backend))
		wlr_multi_for_each_backend(backend, check_nested, &nested);
	else
		check_nested(backend, &nested);
	return nested;
}

static void setup(void) {
	server.display = wl_display_create();
	server.event_loop = wl_display_get_event_loop(server.display);

	sigint_source = wl_event_loop_add_signal(server.event_loop, SIGINT, handle_signal, NULL);
	sigterm_source = wl_event_loop_add_signal(server.event_loop, SIGTERM, handle_signal, NULL);
	struct sigaction sa = {.sa_handler = handle_sigchld, .sa_flags = SA_NOCLDSTOP | SA_RESTART};
	sigemptyset(&sa.sa_mask);
	sigaction(SIGCHLD, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	supervise_init();

	server.backend = wlr_backend_autocreate(server.event_loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "failed to create backend");
		exit(1);
	}

	/* Running inside another compositor: use Alt so the host keeps Super.
	 * Ask the backend rather than the environment, which a login manager
	 * may leave DISPLAY or WAYLAND_DISPLAY in. */
	server.nested = backend_is_nested(server.backend);
	server.modkey = server.nested ? WLR_MODIFIER_ALT : WLR_MODIFIER_LOGO;

	server.scene = wlr_scene_create();
	for (int i = 0; i < LAYER_COUNT; i++)
		server.layers[i] = wlr_scene_tree_create(&server.scene->tree);

	server.renderer = fx_renderer_create(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "failed to create renderer");
		exit(1);
	}
	server.gpu_lost.notify = gpu_lost;
	wl_signal_add(&server.renderer->events.lost, &server.gpu_lost);

	/* shm + linux-dmabuf. dmabuf is wired into the scene so it can hand
	 * clients feedback for direct scanout of fullscreen surfaces. */
	wlr_renderer_init_wl_shm(server.renderer, server.display);
	if (wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DMABUF)) {
		wlr_scene_set_linux_dmabuf_v1(server.scene,
			wlr_linux_dmabuf_v1_create_with_renderer(server.display, 5, server.renderer));
	}

	/* Explicit sync: the fix for NVIDIA flicker and stutter */
	int drm_fd = wlr_renderer_get_drm_fd(server.renderer);
	if (drm_fd >= 0 && server.renderer->features.timeline &&
			server.backend->features.timeline) {
		wlr_linux_drm_syncobj_manager_v1_create(server.display, 1, drm_fd);
		wlr_log(WLR_INFO, "explicit sync enabled");
	}

	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "failed to create allocator");
		exit(1);
	}

	server.compositor = wlr_compositor_create(server.display, 6, server.renderer);
	wlr_subcompositor_create(server.display);
	wlr_data_device_manager_create(server.display);
	wlr_primary_selection_v1_device_manager_create(server.display);
	wlr_data_control_manager_v1_create(server.display);
	wlr_ext_data_control_manager_v1_create(server.display, 1);
	wlr_export_dmabuf_manager_v1_create(server.display);
	wlr_screencopy_manager_v1_create(server.display);
	/* What xdg-desktop-portal-wlr 0.8 records screens with; on old
	 * screencopy alone it falls back to a path that freezes after the first
	 * frame on some drivers */
	wlr_ext_image_copy_capture_manager_v1_create(server.display, 1);
	wlr_ext_output_image_capture_source_manager_v1_create(server.display, 1);
	wlr_viewporter_create(server.display);
	wlr_single_pixel_buffer_manager_v1_create(server.display);
	wlr_fractional_scale_manager_v1_create(server.display, 1);
	wlr_presentation_create(server.display, server.backend, 2);
	wlr_alpha_modifier_v1_create(server.display);
	wlr_scene_set_gamma_control_manager_v1(server.scene,
		wlr_gamma_control_manager_v1_create(server.display));

	server.output_layout = wlr_output_layout_create(server.display);
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	wlr_xdg_output_manager_v1_create(server.display, server.output_layout);
	outputs_init();
	wl_list_init(&server.outputs);
	server.new_output.notify = output_new;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);

	wl_list_init(&server.toplevels);
	wl_list_init(&server.focus_stack);
	server.xdg_shell = wlr_xdg_shell_create(server.display, 6);
	server.new_xdg_toplevel.notify = xdg_new_toplevel;
	wl_signal_add(&server.xdg_shell->events.new_toplevel, &server.new_xdg_toplevel);
	server.new_xdg_popup.notify = xdg_new_popup;
	wl_signal_add(&server.xdg_shell->events.new_popup, &server.new_xdg_popup);

	/* Ask clients not to draw their own title bars */
	wlr_server_decoration_manager_set_default_mode(
		wlr_server_decoration_manager_create(server.display),
		WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	struct wlr_xdg_decoration_manager_v1 *deco =
		wlr_xdg_decoration_manager_v1_create(server.display);
	server.new_decoration.notify = xdg_new_decoration;
	wl_signal_add(&deco->events.new_toplevel_decoration, &server.new_decoration);

	struct wlr_layer_shell_v1 *layer_shell = wlr_layer_shell_v1_create(server.display, 4);
	server.new_layer_surface.notify = layer_new_surface;
	wl_signal_add(&layer_shell->events.new_surface, &server.new_layer_surface);

	cursor_init();
	seat_init();
	protocols_init();
}

static void cleanup(void) {
	supervise_stop();
	xwayland_finish();
	overview_close(); /* its pictures hold client buffers too */
	switcher_finish();
	wl_display_destroy_clients(server.display);
	/* Closing them all left fading snapshots holding their buffers */
	anim_finish();
	ipc_finish();
	protocols_finish();
	outputs_finish();
	supervise_finish();
	wl_event_source_remove(sigint_source);
	wl_event_source_remove(sigterm_source);

	/* wlroots asserts that nothing still listens to an object it destroys */
	struct wl_listener *listeners[] = {
		&server.new_output, &server.new_input,
		&server.new_xdg_toplevel, &server.new_xdg_popup, &server.new_decoration,
		&server.new_layer_surface,
		&server.cursor_motion, &server.cursor_motion_absolute,
		&server.cursor_button, &server.cursor_axis, &server.cursor_frame,
		&server.request_cursor, &server.request_cursor_shape,
		&server.pointer_focus_change, &server.request_set_selection,
		&server.request_set_primary_selection, &server.request_start_drag,
		&server.gpu_lost,
	};
	for (size_t i = 0; i < LENGTH(listeners); i++)
		wl_list_remove(&listeners[i]->link);

	/* Destroying the backend also destroys outputs and inputs, whose
	 * handlers still look at the cursor, so it goes first */
	wlr_backend_destroy(server.backend);
	input_finish();
	wlr_xcursor_manager_destroy(server.cursor_mgr);
	wlr_cursor_destroy(server.cursor);
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wl_display_destroy(server.display);
	config_finish();
	nightlight_finish();
}

static void usage(const char *argv0) {
	printf("Usage: %s [-c config] [-s startup command] [-d] [-v]\n", argv0);
}

int main(int argc, char *argv[]) {
	const char *startup_cmd = NULL, *config_file = NULL;
	enum wlr_log_importance log_level = WLR_ERROR;
	int c;
	while ((c = getopt(argc, argv, "c:s:dhv")) != -1) {
		switch (c) {
		case 'c':
			config_file = optarg;
			break;
		case 's':
			startup_cmd = optarg;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 'v':
			puts("blisswm " BLISSWM_VERSION);
			return 0;
		default:
			usage(argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	if (optind < argc) {
		usage(argv[0]);
		return 1;
	}
	wlr_log_init(log_level, NULL);

	setup();
	/* Before the backend starts, so the first keyboard gets its layout */
	config_init(config_file);

	const char *socket = wl_display_add_socket_auto(server.display);
	if (!socket) {
		wlr_log(WLR_ERROR, "failed to open a Wayland socket");
		wlr_backend_destroy(server.backend);
		return 1;
	}
	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "failed to start backend");
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.display);
		return 1;
	}

	setenv("WAYLAND_DISPLAY", socket, true);
	setenv("XDG_CURRENT_DESKTOP", "blisswm", true);
	/* Children get our Xwayland, never the host's X server */
	unsetenv("DISPLAY");
	xwayland_init();
	ipc_init(socket);
	/* Portals (screen sharing, screenshots) and other D-Bus services need
	 * to know where we are. Only for a real login (one with a session on a
	 * VT): a nested or headless blisswm would point the real session's
	 * screen sharing at itself, and break it once it exits. */
	if (server.session) {
		setenv("XDG_SESSION_TYPE", "wayland", true);
		spawn("dbus-update-activation-environment --systemd "
			"WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE BLISSWM_SOCKET");
	}
	config_run_execs();
	config_theme_apps_start();
	session_restore();
	firstrun_welcome();
	if (startup_cmd)
		spawn(startup_cmd);

	wlr_log(WLR_INFO, "blisswm running on WAYLAND_DISPLAY=%s%s", socket,
		server.nested ? " (nested, mod = Alt)" : "");
	wl_display_run(server.display);

	/* Before the apps go: what's open, for the next login, and as habits */
	habits_logout();
	gamemode_finish();
	session_save();
	session_finish();
	cleanup();
	return 0;
}
