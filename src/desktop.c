// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"
#include <assert.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "common/scene-helpers.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "dnd.h"
#include "labwc.h"
#include "layers.h"
#include "node.h"
#include "output.h"
#include "show-desktop.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

void
desktop_arrange_all_views(void)
{
	/*
	 * Adjust window positions/sizes. Skip views with no size since
	 * we can't do anything useful with them; they will presumably
	 * be initialized with valid positions/sizes later.
	 *
	 * We do not simply check view->mapped/been_mapped here because
	 * views can have maximized/fullscreen geometry applied while
	 * still unmapped. We do want to adjust the geometry of those
	 * views.
	 */
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		if (!wlr_box_empty(&view->pending)) {
			view_adjust_for_layout_change(view);
		}
	}
}

static void
set_or_offer_focus(struct view *view)
{
	struct seat *seat = &server.seat;
	switch (view_wants_focus(view)) {
	case VIEW_WANTS_FOCUS_ALWAYS:
		if (view->surface != seat->wlr_seat->keyboard_state.focused_surface) {
			seat_focus_surface(seat, view->surface);
		}
		break;
	case VIEW_WANTS_FOCUS_LIKELY:
	case VIEW_WANTS_FOCUS_UNLIKELY:
		if (view->surface != seat->wlr_seat->keyboard_state.focused_surface) {
			view_offer_focus(view);
		}
		break;
	case VIEW_WANTS_FOCUS_NEVER:
		break;
	}
}

static int
handle_auto_raise_timer(void *data)
{
	(void)data;
	struct view *view = server.pending_auto_raise_view;
	server.pending_auto_raise_view = NULL;

	if (view && view->mapped) {
		view_move_to_front(view);
	}
	return 0; /* ignored per wl_event_loop docs */
}

void
desktop_cancel_pending_auto_raise(void)
{
	server.pending_auto_raise_view = NULL;
	if (server.pending_auto_raise_timer) {
		/* Disarm by setting to 0 ms */
		wl_event_source_timer_update(server.pending_auto_raise_timer, 0);
	}
}

static void
schedule_delayed_auto_raise(struct view *view)
{
	server.pending_auto_raise_view = view;
	if (!server.pending_auto_raise_timer) {
		server.pending_auto_raise_timer =
			wl_event_loop_add_timer(server.wl_event_loop,
				handle_auto_raise_timer, NULL);
	}
	wl_event_source_timer_update(server.pending_auto_raise_timer,
		rc.raise_on_focus_delay_ms);
}

/*
 * The raise_on_focus_delay is only meant to dampen z-order churn from
 * focus-follows-mouse cursor passes. Explicit focus changes (alt-tab,
 * Focus action, xdg/xwayland activation, etc.) should raise immediately.
 * allow_delay is therefore only set when the caller is the sloppy-focus
 * path in desktop_focus_view_or_surface().
 */
static void
desktop_focus_view_internal(struct view *view, bool raise, bool allow_delay)
{
	assert(view);
	/*
	 * Guard against views with no mapped surfaces when handling
	 * 'request_activate' and 'request_minimize'.
	 */
	if (!view->surface) {
		return;
	}

	if (server.input_mode == LAB_INPUT_STATE_CYCLE) {
		wlr_log(WLR_DEBUG, "not focusing window while window switching");
		return;
	}

	if (view->minimized) {
		/*
		 * Unminimizing will map the view which triggers a call to this
		 * function again (with raise=true).
		 */
		view_minimize(view, false);
		return;
	}

	if (!view->mapped) {
		return;
	}

	/*
	 * Switch workspace if necessary to make the view visible
	 * (unnecessary for omnipresent views).
	 */
	if (!view->visible_on_all_workspaces) {
		workspaces_switch_to(view->workspace, /*update_focus*/ false);
	}

	/*
	 * A new focus change supersedes any pending auto-raise from a
	 * previous focus event, regardless of whether we raise now.
	 */
	desktop_cancel_pending_auto_raise();
	if (raise) {
		if (allow_delay && rc.raise_on_focus_delay_ms > 0) {
			schedule_delayed_auto_raise(view);
		} else {
			view_move_to_front(view);
		}
	}

	/*
	 * If any child/sibling of the view is a modal dialog, focus
	 * the dialog instead. It does not need to be raised separately
	 * since view_move_to_front() raises all sibling views together.
	 */
	struct view *dialog = view_get_modal_dialog(view);
	set_or_offer_focus(dialog ? dialog : view);

	show_desktop_reset();
}

void
desktop_focus_view(struct view *view, bool raise)
{
	desktop_focus_view_internal(view, raise, /*allow_delay*/ false);
}

/* TODO: focus layer-shell surfaces also? */
void
desktop_focus_view_or_surface(struct seat *seat, struct view *view,
		struct wlr_surface *surface, bool raise)
{
	assert(view || surface);
	if (view) {
		desktop_focus_view_internal(view, raise, /*allow_delay*/ true);
#if HAVE_XWAYLAND
	} else {
		struct wlr_xwayland_surface *xsurface =
			wlr_xwayland_surface_try_from_wlr_surface(surface);
		if (xsurface && wlr_xwayland_surface_override_redirect_wants_focus(xsurface)) {
			seat_focus_surface(seat, surface);
		}
#endif
	}
}

static const struct view_impl placeholder_view_impl = { 0 };

static void
placeholder_view_destroy(struct view *view)
{
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->link);
	wlr_scene_node_destroy(&view->scene_tree->node);
	zfree(view);
}

static void
placeholder_view_handle_destroy(struct wl_listener *listener, void *data)
{
	struct view *view = wl_container_of(listener, view, destroy);
	placeholder_view_destroy(view);
}

static struct view *
placeholder_view_create(struct wl_client *client, struct view *original)
{
	struct view *view = znew(*view);
	view->type = LAB_PLACEHOLDER_VIEW;
	view->impl = &placeholder_view_impl;
	view->mapped = false;
	view->output = original->output;
	view->workspace = original->workspace;
	view->placeholder_focus = original == server.active_view;

	view->destroy.notify = placeholder_view_handle_destroy;
	wl_client_add_destroy_listener(client, &view->destroy);

	view->scene_tree = lab_wlr_scene_tree_create(
		original->scene_tree->node.parent);
	wlr_scene_node_set_enabled(&view->scene_tree->node, false);

	return view;
}

static struct wl_client *
desktop_view_wl_client(struct view *view)
{
	if (view->surface && view->surface->resource) {
		return view->surface->resource->client;
	}
	return NULL;
}

static struct view *
client_get_other_view(struct wl_client *client, struct view *view)
{
	struct wl_listener *listener =
		wl_client_get_destroy_listener(client, placeholder_view_handle_destroy);
	if (listener) {
		struct view *placeholder = wl_container_of(listener, placeholder, destroy);
		return placeholder;
	}

	struct view *v;
	wl_list_for_each(v, &server.views, link) {
		if (v == view || !v->mapped) {
			continue;
		}
		if (desktop_view_wl_client(v) == client) {
			return v;
		}
	}

	return NULL;
}

void
desktop_autofocus_view(struct view *view)
{
	struct wl_client *client = desktop_view_wl_client(view);
	if (!client) {
		desktop_focus_view(view, /* raise */ true);
		return;
	}

	struct view *other = client_get_other_view(client, view);
	if (other) {
		view_set_output(view, other->output);
		view_move_to_workspace(view, other->workspace);
	}

	if (!other || other == server.active_view || other->placeholder_focus) {
		desktop_focus_view(view, /* raise */ true);
	} else {
		wl_list_remove(&view->link);
		wl_list_insert(other->link.prev, &view->link);
		wlr_scene_node_place_above(&view->scene_tree->node,
			&other->scene_tree->node);
	}

	if (other && other->type == LAB_PLACEHOLDER_VIEW) {
		placeholder_view_destroy(other);
	}
}

void
desktop_create_placeholder(struct view *view)
{
	struct wl_client *client = desktop_view_wl_client(view);
	if (!client) {
		return;
	}

	if (client_get_other_view(client, view)) {
		return;
	}

	struct view *placeholder = placeholder_view_create(client, view);
	wlr_scene_node_place_below(&placeholder->scene_tree->node,
		&view->scene_tree->node);
	wl_list_insert(&view->link, &placeholder->link);
}

static struct view *
desktop_topmost_focusable_view(void)
{
	struct view *view;
	for_each_view(view, &server.views,
			LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
		if (!view->minimized) {
			return view;
		}
	}
	return NULL;
}

void
desktop_focus_topmost_view(void)
{
	struct view *view = desktop_topmost_focusable_view();
	if (view) {
		desktop_focus_view(view, /*raise*/ true);
	} else {
		/*
		 * Defocus previous focused surface/view if no longer
		 * focusable (e.g. unmapped or on a different workspace).
		 */
		seat_focus_surface(&server.seat, NULL);
	}
}

void
desktop_focus_output(struct output *output)
{
	if (!output_is_usable(output) || server.input_mode
			!= LAB_INPUT_STATE_PASSTHROUGH) {
		return;
	}
	struct view *view;
	for_each_view(view, &server.views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
		if (view->outputs & output->id_bit) {
			desktop_focus_view(view, /*raise*/ false);
			wlr_cursor_warp(server.seat.cursor, NULL,
				view->current.x + view->current.width / 2,
				view->current.y + view->current.height / 2);
			cursor_update_focus();
			return;
		}
	}
	/* No view found on desired output */
	struct wlr_box layout_box;
	wlr_output_layout_get_box(server.output_layout,
		output->wlr_output, &layout_box);
	wlr_cursor_warp(server.seat.cursor, NULL,
		layout_box.x + output->usable_area.x + output->usable_area.width / 2,
		layout_box.y + output->usable_area.y + output->usable_area.height / 2);
	cursor_update_focus();
}

void
desktop_update_top_layer_visibility(void)
{
	struct view *view;
	struct output *output;
	uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;

	/* Enable all top layers */
	wl_list_for_each(output, &server.outputs, link) {
		if (!output_is_usable(output)) {
			continue;
		}
		wlr_scene_node_set_enabled(&output->layer_tree[top]->node, true);
	}

	/*
	 * And disable them again when there is a fullscreen view without
	 * any views above it
	 */
	uint64_t outputs_covered = 0;
	for_each_view(view, &server.views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
		if (view->minimized) {
			continue;
		}
		if (!output_is_usable(view->output)) {
			continue;
		}
		if (view->fullscreen && !(view->outputs & outputs_covered)) {
			wlr_scene_node_set_enabled(
				&view->output->layer_tree[top]->node, false);
		}
		outputs_covered |= view->outputs;
	}
}

/*
 * Work around rounding issues in some clients (notably Qt apps) where
 * cursor coordinates in the rightmost or bottom pixel are incorrectly
 * rounded up, putting them outside the surface bounds. The effect is
 * especially noticeable in right/bottom desktop panels, since driving
 * the cursor to the edge of the screen no longer works.
 *
 * Under X11, such rounding issues went unnoticed since cursor positions
 * were always integers (i.e. whole pixel boundaries) anyway. Until more
 * clients/toolkits are fractional-pixel clean, limit surface cursor
 * coordinates to (w - 1, h - 1) as a workaround.
 */
static void
avoid_edge_rounding_issues(struct cursor_context *ctx)
{
	if (!ctx->surface) {
		return;
	}

	int w = ctx->surface->current.width;
	int h = ctx->surface->current.height;
	/*
	 * The cursor isn't expected to be outside the surface bounds
	 * here, but check (sx < w, sy < h) just in case.
	 */
	if (ctx->sx > w - 1 && ctx->sx < w) {
		ctx->sx = w - 1;
	}
	if (ctx->sy > h - 1 && ctx->sy < h) {
		ctx->sy = h - 1;
	}
}

/* TODO: make this less big and scary */
struct cursor_context
get_cursor_context(void)
{
	struct cursor_context ret = {.type = LAB_NODE_NONE};
	struct wlr_cursor *cursor = server.seat.cursor;

	/* Prevent drag icons to be on top of the hitbox detection */
	if (server.seat.drag.active) {
		dnd_icons_show(&server.seat, false);
	}

	struct wlr_scene_node *node =
		wlr_scene_node_at(&server.scene->tree.node,
			cursor->x, cursor->y, &ret.sx, &ret.sy);

	if (server.seat.drag.active) {
		dnd_icons_show(&server.seat, true);
	}

	if (!node) {
		ret.type = LAB_NODE_ROOT;
		return ret;
	}
	ret.node = node;
	ret.surface = lab_wlr_surface_from_node(node);

	avoid_edge_rounding_issues(&ret);

#if HAVE_XWAYLAND
	/* TODO: attach LAB_NODE_UNMANAGED node-descriptor to unmanaged surfaces */
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		if (node->parent == server.unmanaged_tree) {
			ret.type = LAB_NODE_UNMANAGED;
			return ret;
		}
	}
#endif
	while (node) {
		struct node_descriptor *desc = node->data;
		if (desc) {
			switch (desc->type) {
			case LAB_NODE_VIEW:
			case LAB_NODE_XDG_POPUP:
				ret.view = desc->view;
				if (ret.surface) {
					ret.type = LAB_NODE_CLIENT;
				} else {
					/* e.g. when cursor is on resize-indicator */
					ret.type = LAB_NODE_NONE;
				}
				return ret;
			case LAB_NODE_LAYER_SURFACE:
				/*
				 * The scene node and its wlr_surface are not
				 * created and destroyed atomically with respect
				 * to input.  The layer-surface can be NULL
				 * while it is being committed, reconfigured,
				 * resized or destroyed.
				 */
				if (ret.surface) {
					ret.type = LAB_NODE_LAYER_SURFACE;
				} else {
					ret.type = LAB_NODE_NONE;
				}
				return ret;
			case LAB_NODE_LAYER_POPUP:
			case LAB_NODE_SESSION_LOCK_SURFACE:
			case LAB_NODE_IME_POPUP:
				ret.type = LAB_NODE_CLIENT;
				return ret;
			case LAB_NODE_MENUITEM:
				/* Always return the top scene node for menu items */
				ret.node = node;
				ret.type = LAB_NODE_MENUITEM;
				return ret;
			case LAB_NODE_CYCLE_OSD_ITEM:
				/* Always return the top scene node for osd items */
				ret.node = node;
				ret.type = LAB_NODE_CYCLE_OSD_ITEM;
				return ret;
			case LAB_NODE_BUTTON_FIRST...LAB_NODE_BUTTON_LAST:
			case LAB_NODE_SSD_ROOT:
			case LAB_NODE_TITLE:
			case LAB_NODE_TITLEBAR:
				/* Always return the top scene node for ssd parts */
				ret.node = node;
				ret.view = desc->view;
				/*
				 * A node_descriptor attached to a ssd part
				 * must have an associated view.
				 */
				assert(ret.view);

				/*
				 * When cursor is on the ssd border or extents,
				 * desc->type is usually LAB_NODE_SSD_ROOT.
				 * But desc->type can also be LAB_NODE_TITLEBAR
				 * when cursor is on the curved border at the
				 * titlebar.
				 *
				 * ssd_get_resizing_type() overwrites both of
				 * them with LAB_NODE_{BORDER,CORNER}_* node
				 * types, which are mapped to mouse contexts
				 * like Left and TLCorner.
				 */
				ret.type = ssd_get_resizing_type(ret.view->ssd, cursor);
				if (ret.type == LAB_NODE_NONE) {
					/*
					 * If cursor is not on border/extents,
					 * just use desc->type which should be
					 * mapped to mouse contexts like Title,
					 * Titlebar and Iconify.
					 */
					ret.type = desc->type;
				}

				return ret;
			case LAB_NODE_REGION_DROP_INDICATOR:
				ret.type = desc->type;
				return ret;
			default:
				/* Other node types are not attached a scene node */
				wlr_log(WLR_ERROR, "unexpected node type: %d", desc->type);
				break;
			}
		}

		/* node->parent is always a *wlr_scene_tree */
		node = node->parent ? &node->parent->node : NULL;
	}

	/*
	 * TODO: add node descriptors for the OSDs and reinstate
	 *       wlr_log(WLR_DEBUG, "Unknown node detected");
	 */
	return ret;
}
