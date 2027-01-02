// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdlib.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>
#include "common/lab-scene-rect.h"
#include "common/macros.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "edges.h"
#include "input/keyboard.h"
#include "labwc.h"
#include "output.h"
#include "regions.h"
#include "resize-indicator.h"
#include "ssd.h"
#include "view.h"
#include "window-rules.h"

#define COUPLED_BORDER_TOLERANCE 2

struct coupled_resize_view *
interactive_coupled_from_view(struct view *view)
{
	struct coupled_resize_view *coupled;
	wl_list_for_each(coupled, &server.coupled_resize_views, link) {
		if (coupled->view == view) {
			return coupled;
		}
	}
	return NULL;
}

static void
coupled_resize_view_destroy(struct coupled_resize_view *coupled)
{
	if (coupled->view->resize_outlines.rect) {
		wlr_scene_node_set_enabled(
			&coupled->view->resize_outlines.rect->tree->node, false);
	}
	wl_list_remove(&coupled->link);
	free(coupled);
}

static void
interactive_coupled_remove(struct view *view)
{
	struct coupled_resize_view *coupled = interactive_coupled_from_view(view);
	if (coupled) {
		coupled_resize_view_destroy(coupled);
	}
}

static void
interactive_coupled_clear(void)
{
	struct coupled_resize_view *coupled, *tmp;
	wl_list_for_each_safe(coupled, tmp, &server.coupled_resize_views, link) {
		coupled_resize_view_destroy(coupled);
	}
}

static bool
borders_adjacent(int dist)
{
	if (abs(dist) <= COUPLED_BORDER_TOLERANCE) {
		return true;
	}
	if (rc.gap > 0 && abs(dist - rc.gap) <= COUPLED_BORDER_TOLERANCE) {
		return true;
	}
	return false;
}

static bool
ranges_overlap(int a1, int a2, int b1, int b2)
{
	return MAX(a1, b1) < MIN(a2, b2);
}

static bool
view_can_couple_resize(struct view *candidate, struct view *grabbed)
{
	if (candidate == grabbed || candidate->minimized
			|| candidate->shaded || candidate->fullscreen) {
		return false;
	}
	if (candidate->output != grabbed->output
			|| !output_is_usable(candidate->output)) {
		return false;
	}
	if (window_rules_get_property(candidate, "fixedPosition") == LAB_PROP_TRUE
			|| view_has_strut_partial(candidate)) {
		return false;
	}
	return true;
}

static void
interactive_coupled_add(struct view *view, enum lab_edge edges)
{
	struct coupled_resize_view *coupled = znew(*coupled);
	coupled->view = view;
	coupled->grab_box = view->current;
	coupled->resize_edges = edges;
	wl_list_insert(server.coupled_resize_views.prev, &coupled->link);
}

static void
interactive_coupled_find(struct view *view)
{
	interactive_coupled_clear();
	edges_calculate_visibility(view);

	struct wlr_box a = ssd_max_extents(view);
	enum lab_edge edge_x = server.resize_edges & LAB_EDGES_LEFT_RIGHT;
	enum lab_edge edge_y = server.resize_edges & LAB_EDGES_TOP_BOTTOM;

	enum lab_edge opp_x = LAB_EDGE_NONE;
	if (edge_x == LAB_EDGE_LEFT) {
		opp_x = LAB_EDGE_RIGHT;
	} else if (edge_x == LAB_EDGE_RIGHT) {
		opp_x = LAB_EDGE_LEFT;
	}

	enum lab_edge opp_y = LAB_EDGE_NONE;
	if (edge_y == LAB_EDGE_TOP) {
		opp_y = LAB_EDGE_BOTTOM;
	} else if (edge_y == LAB_EDGE_BOTTOM) {
		opp_y = LAB_EDGE_TOP;
	}

	bool has_coupled_x = false;
	bool has_coupled_y = false;

	struct view *v;
	for_each_view(v, &server.views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
		if (!view_can_couple_resize(v, view)) {
			continue;
		}

		struct wlr_box b = ssd_max_extents(v);
		enum lab_edge v_edges = LAB_EDGE_NONE;

		if (opp_x != LAB_EDGE_NONE && (v->edges_visible & opp_x)) {
			int dist_x = (edge_x == LAB_EDGE_RIGHT)
				? (b.x - (a.x + a.width))
				: (a.x - (b.x + b.width));
			if (borders_adjacent(dist_x)
					&& ranges_overlap(a.y, a.y + a.height,
						b.y, b.y + b.height)) {
				v_edges |= opp_x;
				has_coupled_x = true;
			}
		}

		if (opp_y != LAB_EDGE_NONE && (v->edges_visible & opp_y)) {
			int dist_y = (edge_y == LAB_EDGE_BOTTOM)
				? (b.y - (a.y + a.height))
				: (a.y - (b.y + b.height));
			if (borders_adjacent(dist_y)
					&& ranges_overlap(a.x, a.x + a.width,
						b.x, b.x + b.width)) {
				v_edges |= opp_y;
				has_coupled_y = true;
			}
		}

		if (v_edges != LAB_EDGE_NONE) {
			interactive_coupled_add(v, v_edges);
		}
	}

	/*
	 * When dragging an interior corner shared across both axes (e.g. a
	 * 3-window T-junction or 2x2 grid), also couple the aligned edges on
	 * orthogonal neighbors and any diagonal quadrant neighbor.
	 */
	if (has_coupled_x && has_coupled_y) {
		int a_edge_x = (edge_x == LAB_EDGE_RIGHT) ? (a.x + a.width) : a.x;
		int a_edge_y = (edge_y == LAB_EDGE_BOTTOM) ? (a.y + a.height) : a.y;

		struct coupled_resize_view *coupled;
		wl_list_for_each(coupled, &server.coupled_resize_views, link) {
			struct wlr_box b = ssd_max_extents(coupled->view);
			if ((coupled->resize_edges & opp_x)
					&& !(coupled->resize_edges & LAB_EDGES_TOP_BOTTOM)
					&& (coupled->view->edges_visible & edge_y)) {
				int b_edge_y = (edge_y == LAB_EDGE_BOTTOM)
					? (b.y + b.height) : b.y;
				if (abs(b_edge_y - a_edge_y) <= COUPLED_BORDER_TOLERANCE) {
					coupled->resize_edges |= edge_y;
				}
			}
			if ((coupled->resize_edges & opp_y)
					&& !(coupled->resize_edges & LAB_EDGES_LEFT_RIGHT)
					&& (coupled->view->edges_visible & edge_x)) {
				int b_edge_x = (edge_x == LAB_EDGE_RIGHT)
					? (b.x + b.width) : b.x;
				if (abs(b_edge_x - a_edge_x) <= COUPLED_BORDER_TOLERANCE) {
					coupled->resize_edges |= edge_x;
				}
			}
		}

		for_each_view(v, &server.views, LAB_VIEW_CRITERIA_CURRENT_WORKSPACE) {
			if (!view_can_couple_resize(v, view)
					|| interactive_coupled_from_view(v)) {
				continue;
			}
			if (!(v->edges_visible & opp_x) || !(v->edges_visible & opp_y)) {
				continue;
			}
			struct wlr_box b = ssd_max_extents(v);
			int dist_x = (edge_x == LAB_EDGE_RIGHT)
				? (b.x - (a.x + a.width))
				: (a.x - (b.x + b.width));
			int dist_y = (edge_y == LAB_EDGE_BOTTOM)
				? (b.y - (a.y + a.height))
				: (a.y - (b.y + b.height));
			if (borders_adjacent(dist_x) && borders_adjacent(dist_y)) {
				interactive_coupled_add(v, opp_x | opp_y);
			}
		}
	}

	struct coupled_resize_view *coupled;
	wl_list_for_each(coupled, &server.coupled_resize_views, link) {
		enum view_axis maximized = coupled->view->maximized;
		if (coupled->resize_edges & LAB_EDGES_LEFT_RIGHT) {
			maximized &= ~VIEW_AXIS_HORIZONTAL;
		}
		if (coupled->resize_edges & LAB_EDGES_TOP_BOTTOM) {
			maximized &= ~VIEW_AXIS_VERTICAL;
		}
		view_set_maximized(coupled->view, maximized);
		view_set_untiled(coupled->view);
		coupled->grab_box = coupled->view->current;
	}
}

/*
 *   pos_old  pos_cursor
 *      v         v
 *      +---------+-------------------+
 *      <-----------size_old---------->
 *
 *      return value
 *           v
 *           +----+---------+
 *           <---size_new--->
 */
static int
max_move_scale(double pos_cursor, double pos_old, double size_old,
		double size_new)
{
	double anchor_frac = (pos_cursor - pos_old) / size_old;
	int pos_new = pos_cursor - (size_new * anchor_frac);
	if (pos_new < pos_old) {
		/* Clamp by using the old offsets of the maximized window */
		pos_new = pos_old;
	}
	return pos_new;
}

void
interactive_anchor_to_cursor(struct wlr_box *geo)
{
	assert(server.input_mode == LAB_INPUT_STATE_MOVE);
	if (wlr_box_empty(geo)) {
		return;
	}
	/* Resize grab_box while anchoring it to grab_{x,y} */
	server.grab_box.x = max_move_scale(server.grab_x, server.grab_box.x,
		server.grab_box.width, geo->width);
	server.grab_box.y = max_move_scale(server.grab_y, server.grab_box.y,
		server.grab_box.height, geo->height);
	server.grab_box.width = geo->width;
	server.grab_box.height = geo->height;

	geo->x = server.grab_box.x + (server.seat.cursor->x - server.grab_x);
	geo->y = server.grab_box.y + (server.seat.cursor->y - server.grab_y);
}

/*
 * Called before interactive_begin() to set the initial grab parameters
 * (cursor position and view geometry). Once the cursor actually moves,
 * then interactive_begin() is called.
 */
void
interactive_set_grab_context(const struct cursor_context *ctx)
{
	if (!ctx->view) {
		return;
	}
	if (server.input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return;
	}

	server.grabbed_view = ctx->view;
	server.grab_x = server.seat.cursor->x;
	server.grab_y = server.seat.cursor->y;
	server.grab_box = ctx->view->current;
	server.resize_edges =
		cursor_get_resize_edges(server.seat.cursor, ctx);
}

void
interactive_begin(struct view *view, enum input_mode mode, enum lab_edge edges)
{
	assert(view);
	/*
	 * This function sets up an interactive move or resize operation, where
	 * the compositor stops propagating pointer events to clients and
	 * instead consumes them itself, to move or resize windows.
	 */
	struct seat *seat = &server.seat;

	if (server.input_mode != LAB_INPUT_STATE_PASSTHROUGH
			|| view != server.grabbed_view) {
		return;
	}

	/* Prevent moving/resizing fixed-position and panel-like views */
	if (window_rules_get_property(view, "fixedPosition") == LAB_PROP_TRUE
			|| view_has_strut_partial(view)) {
		return;
	}

	enum lab_cursors cursor_shape = LAB_CURSOR_DEFAULT;

	switch (mode) {
	case LAB_INPUT_STATE_MOVE:
		if (view->fullscreen) {
			/**
			 * We don't allow moving fullscreen windows.
			 *
			 * If you think there is a good reason to allow
			 * it, feel free to open an issue explaining
			 * your use-case.
			 */
			return;
		}

		/* Store natural geometry at start of move */
		view_store_natural_geometry(view);

		/* Prevent region snapping when just moving via A-Left mousebind */
		seat->region_prevent_snap = keyboard_get_all_modifiers(seat);

		cursor_shape = LAB_CURSOR_GRAB;
		break;
	case LAB_INPUT_STATE_RESIZE: {
		if (view->shaded || view->fullscreen) {
			/*
			 * We don't allow resizing while shaded or fullscreen.
			 * Maximized views are handled below by un-maximizing
			 * the axes being resized while keeping the current
			 * geometry as the starting point.
			 */
			return;
		}

		/*
		 * Override resize edges if specified explicitly.
		 * Otherwise, they were set already from cursor context.
		 */
		if (edges != LAB_EDGE_NONE) {
			server.resize_edges = edges;
		}

		/*
		 * If tiled or maximized, reset tiled state and un-maximize
		 * the axes that are being resized, but keep the same
		 * geometry as the starting point.
		 */
		enum view_axis maximized = view->maximized;
		if (server.resize_edges & LAB_EDGES_LEFT_RIGHT) {
			maximized &= ~VIEW_AXIS_HORIZONTAL;
		}
		if (server.resize_edges & LAB_EDGES_TOP_BOTTOM) {
			maximized &= ~VIEW_AXIS_VERTICAL;
		}
		view_set_maximized(view, maximized);
		view_set_untiled(view);
		interactive_coupled_find(view);
		cursor_shape = cursor_get_from_edge(server.resize_edges);
		break;
	}
	default:
		/* Should not be reached */
		return;
	}

	seat_focus_override_begin(seat, mode, cursor_shape);

	/*
	 * Un-tile maximized/tiled view immediately if <unSnapThreshold> is
	 * zero. Otherwise, un-tile it later in cursor motion handler.
	 * If the natural geometry is unknown (possible with xdg-shell views),
	 * then we set a size of 0x0 here and determine the correct geometry
	 * later. See do_late_positioning() in xdg.c.
	 */
	if (mode == LAB_INPUT_STATE_MOVE && !view_is_floating(view)
			&& rc.unsnap_threshold <= 0) {
		struct wlr_box natural_geo = view->natural_geometry;
		interactive_anchor_to_cursor(&natural_geo);
		/* Shaded clients will not process resize events until unshaded */
		view_set_shade(view, false);
		view_set_maximized(view, VIEW_AXIS_NONE);
		view_set_untiled(view);
		view_move_resize(view, natural_geo);
	}

	if (rc.resize_indicator) {
		resize_indicator_show(view);
	}
	if (rc.window_edge_strength && mode != LAB_INPUT_STATE_RESIZE) {
		edges_calculate_visibility(view);
	}
	if (!seat->region_prevent_snap && mode == LAB_INPUT_STATE_MOVE) {
		regions_set_drop_indicator_enabled(true);
	}
}

bool
edge_from_cursor(struct seat *seat, struct output **dest_output,
		enum lab_edge *edge1, enum lab_edge *edge2)
{
	*dest_output = NULL;
	*edge1 = LAB_EDGE_NONE;
	*edge2 = LAB_EDGE_NONE;

	if (!view_is_floating(server.grabbed_view)) {
		return false;
	}

	if (rc.snap_edge_range_inner == 0 && rc.snap_edge_range_outer == 0) {
		return false;
	}

	struct output *output = output_nearest_to_cursor();
	if (!output_is_usable(output)) {
		wlr_log(WLR_ERROR, "output at cursor is unusable");
		return false;
	}
	*dest_output = output;

	double cursor_x = seat->cursor->x;
	double cursor_y = seat->cursor->y;

	int top_range = rc.snap_edge_range_outer;
	int bottom_range = rc.snap_edge_range_outer;
	int left_range = rc.snap_edge_range_outer;
	int right_range = rc.snap_edge_range_outer;
	if (wlr_output_layout_adjacent_output(server.output_layout, WLR_DIRECTION_UP,
			output->wlr_output, cursor_x, cursor_y)) {
		top_range = rc.snap_edge_range_inner;
	}
	if (wlr_output_layout_adjacent_output(server.output_layout, WLR_DIRECTION_DOWN,
			output->wlr_output, cursor_x, cursor_y)) {
		bottom_range = rc.snap_edge_range_inner;
	}
	if (wlr_output_layout_adjacent_output(server.output_layout, WLR_DIRECTION_LEFT,
			output->wlr_output, cursor_x, cursor_y)) {
		left_range = rc.snap_edge_range_inner;
	}
	if (wlr_output_layout_adjacent_output(server.output_layout, WLR_DIRECTION_RIGHT,
			output->wlr_output, cursor_x, cursor_y)) {
		right_range = rc.snap_edge_range_inner;
	}

	/* Translate into output local coordinates */
	wlr_output_layout_output_coords(server.output_layout,
		output->wlr_output, &cursor_x, &cursor_y);

	struct wlr_box *area = &output->usable_area;

	int top = cursor_y - area->y;
	int bottom = area->y + area->height - cursor_y;
	int left = cursor_x - area->x;
	int right = area->x + area->width - cursor_x;

	if (top < top_range) {
		*edge1 = LAB_EDGE_TOP;
	} else if (bottom < bottom_range) {
		*edge1 = LAB_EDGE_BOTTOM;
	} else if (left < left_range) {
		*edge1 = LAB_EDGE_LEFT;
	} else if (right < right_range) {
		*edge1 = LAB_EDGE_RIGHT;
	} else {
		return false;
	}

	if (*edge1 == LAB_EDGE_TOP || *edge1 == LAB_EDGE_BOTTOM) {
		if (left < rc.snap_edge_corner_range) {
			*edge2 = LAB_EDGE_LEFT;
		} else if (right < rc.snap_edge_corner_range) {
			*edge2 = LAB_EDGE_RIGHT;
		}
	} else if (*edge1 == LAB_EDGE_LEFT || *edge1 == LAB_EDGE_RIGHT) {
		if (top < rc.snap_edge_corner_range) {
			*edge2 = LAB_EDGE_TOP;
		} else if (bottom < rc.snap_edge_corner_range) {
			*edge2 = LAB_EDGE_BOTTOM;
		}
	}

	return true;
}

/* Returns true if view was snapped to any edge */
static bool
snap_to_edge(struct view *view)
{
	struct output *output;
	enum lab_edge edge1, edge2;
	if (!edge_from_cursor(&server.seat, &output, &edge1, &edge2)) {
		return false;
	}
	enum lab_edge edge = edge1 | edge2;

	view_set_output(view, output);
	if (edge == LAB_EDGE_TOP && rc.snap_top_maximize) {
		/* <topMaximize> */
		view_maximize(view, VIEW_AXIS_BOTH);
	} else {
		view_snap_to_edge(view, edge, /*across_outputs*/ false,
			/*combine*/ false);
	}

	return true;
}

static bool
snap_to_region(struct view *view)
{
	struct region *region = regions_from_cursor();
	if (region) {
		view_snap_to_region(view, region);
		return true;
	}
	return false;
}

void
interactive_finish(struct view *view)
{
	assert(view);

	if (server.grabbed_view != view) {
		regions_set_drop_indicator_enabled(false);
		return;
	}

	if (server.input_mode == LAB_INPUT_STATE_MOVE) {
		if (!snap_to_region(view)) {
			snap_to_edge(view);
		}
	}
	regions_set_drop_indicator_enabled(false);
	interactive_cancel(view);
}

/*
 * Cancels interactive move/resize without changing the state of the of
 * the view in any way. This may leave the tiled state inconsistent with
 * the actual geometry of the view.
 */
void
interactive_cancel(struct view *view)
{
	assert(view);

	interactive_coupled_remove(view);

	if (server.grabbed_view != view) {
		return;
	}

	interactive_coupled_clear();
	server.grabbed_view = NULL;

	/*
	 * It's possible that grabbed_view was set but interactive_begin()
	 * wasn't called yet. In that case, we are done.
	 */
	if (server.input_mode != LAB_INPUT_STATE_MOVE
			&& server.input_mode != LAB_INPUT_STATE_RESIZE) {
		return;
	}

	overlay_finish(&server.seat);

	resize_indicator_hide(view);

	/* Restore keyboard/pointer focus */
	seat_focus_override_end(&server.seat, /*restore_focus*/ true);
}
