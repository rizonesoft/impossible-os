/* ============================================================================
 * test_ui_access.c -- Unit tests for TODO-07 s1 (UI Accessibility Semantic Tree)
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "ui_access.h"
#include "desktop/controls.h"
#include "desktop/terminal.h"
#include "desktop/wm.h"
#include "font_mgr.h"
#include "kernel/atomic.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "libc/string.h"
#include "kernel/test/test.h"

#define UIA_NO_RANGE ((ui_text_surface_range_fn)0)

static void uia_test_setup(void)
{
    wm_test_reset();
    ctrl_init();
    ui_access_test_reset();
}

static void uia_test_teardown(void)
{
    wm_test_reset();
    ui_access_test_reset();
}

/* 1. Tree rebuild, roles, states, values, actions, outer bounds, scrollbar parity, stable IDs */
static void test_uia_tree_rebuild_and_stable_ids(void)
{
    int wh;
    uint32_t wgen;
    int btn, lbl, tb, sb_v, sb_h;
    uint32_t btn_gen, tb_gen, sbv_gen, sbh_gen;
    uint32_t n1, n2;
    ui_node_id_t win_id, btn_id, tb_id, sbv_id, sbh_id;
    ui_node_t wnode, bnode, tnode, snode;
    char name_buf[64];

    uia_test_setup();
    memset(&wnode, 0, sizeof(wnode));
    memset(&bnode, 0, sizeof(bnode));
    memset(&tnode, 0, sizeof(tnode));
    memset(&snode, 0, sizeof(snode));
    memset(name_buf, 0, sizeof(name_buf));

    wh = wm_test_create_window_ex("Gallery", 100, 80, 400, 300, WM_DEFAULT_FLAGS);
    TEST_ASSERT(wh >= 0, "create window");
    if (wh < 0) {
        uia_test_teardown();
        return;
    }
    wgen = wm_get_window_generation(wh);
    TEST_ASSERT(wgen != 0u, "window generation non-zero");

    btn  = ctrl_create_button(wh, 10, 20, 90, 28, "Apply", (ctrl_click_fn)0);
    lbl  = ctrl_create_label(wh, 10, 60, 120, 20, "Status:", CTRL_COLOR_TEXT);
    tb   = ctrl_create_textbox(wh, 10, 90, 180, 26);
    sb_v = ctrl_create_scrollbar(wh, 360, 10, 16, 200, CTRL_SCROLLBAR_VERT, 100, 25);
    sb_h = ctrl_create_scrollbar(wh, 10, 260, 200, 16, CTRL_SCROLLBAR_HORIZ, 100, 25);
    TEST_ASSERT(btn >= 0 && lbl >= 0 && tb >= 0 && sb_v >= 0 && sb_h >= 0, "create 5 controls");
    if (btn < 0 || lbl < 0 || tb < 0 || sb_v < 0 || sb_h < 0) {
        uia_test_teardown();
        return;
    }

    TEST_ASSERT_EQ(ctrl_set_inventory_id(wh, btn, "gallery.apply_btn"), 0, "set btn inventory_id");
    TEST_ASSERT_EQ(ctrl_set_description(wh, btn, "Apply current settings"), 0, "set btn desc");
    TEST_ASSERT_EQ(ctrl_set_accessible_name(wh, tb, "Filter Query"), 0, "set tb name");
    TEST_ASSERT_EQ(ctrl_set_inventory_id(wh, tb, "gallery.filter_input"), 0, "set tb inventory_id");

    /* Upgrade of TODO-05 s8: provider-backed role & name helpers agree with semantic nodes */
    TEST_ASSERT_EQ(ctrl_get_accessible_role(wh, btn), (int)UI_ROLE_BUTTON, "btn role");
    TEST_ASSERT_EQ(ctrl_get_accessible_role(wh, tb), (int)UI_ROLE_TEXTBOX, "tb role");
    if (ctrl_get_accessible_name(wh, btn, name_buf, sizeof(name_buf)) >= 0) {
        TEST_ASSERT_EQ(strcmp(name_buf, "Apply"), 0, "btn name matches");
    } else {
        TEST_ASSERT(0, "btn accessible name lookup");
    }

    /* Scrollbar orientation defaults agree between helper and semantic tree */
    memset(name_buf, 0, sizeof(name_buf));
    if (ctrl_get_accessible_name(wh, sb_v, name_buf, sizeof(name_buf)) > 0) {
        TEST_ASSERT_EQ(strcmp(name_buf, "Vertical ScrollBar"), 0, "vert scrollbar helper name");
    } else {
        TEST_ASSERT(0, "vert scrollbar helper lookup");
    }
    memset(name_buf, 0, sizeof(name_buf));
    if (ctrl_get_accessible_name(wh, sb_h, name_buf, sizeof(name_buf)) > 0) {
        TEST_ASSERT_EQ(strcmp(name_buf, "Horizontal ScrollBar"), 0, "horiz scrollbar helper name");
    } else {
        TEST_ASSERT(0, "horiz scrollbar helper lookup");
    }

    n1 = ui_access_rebuild_tree();
    TEST_ASSERT(n1 >= 7u, "root + window + 5 controls");

    win_id  = ui_access_find_window_node(wh, wgen);
    btn_gen = ctrl_get_generation(wh, btn);
    tb_gen  = ctrl_get_generation(wh, tb);
    sbv_gen = ctrl_get_generation(wh, sb_v);
    sbh_gen = ctrl_get_generation(wh, sb_h);
    btn_id  = ui_access_find_control_node(wh, wgen, btn, btn_gen);
    tb_id   = ui_access_find_control_node(wh, wgen, tb, tb_gen);
    sbv_id  = ui_access_find_control_node(wh, wgen, sb_v, sbv_gen);
    sbh_id  = ui_access_find_control_node(wh, wgen, sb_h, sbh_gen);
    TEST_ASSERT(win_id != UI_NODE_ID_NONE, "window node found");
    TEST_ASSERT(btn_id != UI_NODE_ID_NONE, "button node found");
    TEST_ASSERT(tb_id != UI_NODE_ID_NONE, "textbox node found");

    if (ui_access_get_node(win_id, &wnode) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(wnode.role, UI_ROLE_WINDOW, "window role");
        TEST_ASSERT_EQ(wnode.parent_id, UI_NODE_ID_ROOT, "window parent is root");
        TEST_ASSERT_EQ(wnode.child_count, 5u, "window has 5 children");
        TEST_ASSERT_EQ(wnode.w, 400u + 2u * WM_BORDER_WIDTH, "window outer width");
        TEST_ASSERT_EQ(wnode.h, 300u + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH, "window outer height");
        TEST_ASSERT_EQ(wnode.bg_color, 0u, "window bg_color honestly unavailable (Mica)");
    } else {
        TEST_ASSERT(0, "get window node");
    }

    if (ui_access_get_node(btn_id, &bnode) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(bnode.role, UI_ROLE_BUTTON, "button role");
        TEST_ASSERT_EQ(bnode.parent_id, win_id, "button parent is window");
        TEST_ASSERT_EQ(bnode.sibling_index, 0u, "button sibling index 0");
        TEST_ASSERT((bnode.states & (UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE)) ==
                    (UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE), "button states");
        TEST_ASSERT((bnode.actions & (UI_ACTION_PRESS | UI_ACTION_FOCUS)) ==
                    (UI_ACTION_PRESS | UI_ACTION_FOCUS), "button actions");
        TEST_ASSERT_EQ(strcmp(bnode.name, "Apply"), 0, "button node name");
        TEST_ASSERT_EQ(strcmp(bnode.description, "Apply current settings"), 0, "button node desc");
        TEST_ASSERT_EQ(strcmp(bnode.inventory_id, "gallery.apply_btn"), 0, "button inventory_id");
        TEST_ASSERT_EQ(bnode.x, 100 + (int32_t)WM_BORDER_WIDTH + 10, "button screen x");
        TEST_ASSERT_EQ(bnode.y, 80 + (int32_t)WM_TITLEBAR_HEIGHT + 20, "button screen y");
        TEST_ASSERT_EQ(bnode.tab_index, -1, "no fabricated tab_index without Tab traversal");
    } else {
        TEST_ASSERT(0, "get button node");
    }

    if (ui_access_get_node(tb_id, &tnode) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(tnode.sibling_index, 2u, "textbox sibling index 2");
        TEST_ASSERT_EQ(tnode.tab_index, -1, "textbox tab_index -1");
    } else {
        TEST_ASSERT(0, "get textbox node");
    }

    if (ui_access_get_node(sbv_id, &snode) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(strcmp(snode.name, "Vertical ScrollBar"), 0, "vert scrollbar node name");
    } else {
        TEST_ASSERT(0, "get vert scrollbar node");
    }
    if (ui_access_get_node(sbh_id, &snode) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(strcmp(snode.name, "Horizontal ScrollBar"), 0, "horiz scrollbar node name");
    } else {
        TEST_ASSERT(0, "get horiz scrollbar node");
    }

    /* Rebuild preserves exact stable node IDs */
    n2 = ui_access_rebuild_tree();
    TEST_ASSERT_EQ(n2, n1, "rebuild node count stable");
    TEST_ASSERT_EQ(ui_access_find_window_node(wh, wgen), win_id, "window ID stable");
    TEST_ASSERT_EQ(ui_access_find_control_node(wh, wgen, btn, btn_gen), btn_id, "btn ID stable");
    TEST_ASSERT_EQ(ui_access_find_control_node(wh, wgen, tb, tb_gen), tb_id, "tb ID stable");

    uia_test_teardown();
}

/* 2. Reused WM handle retires stale IDs, rejects gen-0, and stale snapshots never erase live slots */
static void test_uia_handle_reuse_retires_stale_ids(void)
{
    int wh1, wh2;
    uint32_t gen1, gen2;
    int btn1, btn2;
    uint32_t btn1_gen;
    ui_node_id_t win1_id, btn1_id, win2_id;
    ui_node_t tmp;
    struct ctrl_window cw_snap;

    uia_test_setup();
    memset(&tmp, 0, sizeof(tmp));
    memset(&cw_snap, 0, sizeof(cw_snap));

    TEST_ASSERT(ctrl_create_button(0, 4, 4, 40, 20, "Ghost", (ctrl_click_fn)0) >= 0,
                "create synthetic gen-0 button");
    TEST_ASSERT_EQ(ctrl_snapshot_window(0, 0u, &cw_snap), -1, "gen-0 snapshot rejected");

    wh1 = wm_test_create_window_ex("First", 20, 20, 240, 160, WM_DEFAULT_FLAGS);
    TEST_ASSERT(wh1 >= 0, "create first window");
    if (wh1 < 0) {
        uia_test_teardown();
        return;
    }
    gen1 = wm_get_window_generation(wh1);
    TEST_ASSERT_EQ(ctrl_snapshot_window(wh1, gen1, &cw_snap), -1,
                   "live window did not inherit gen-0 synthetic control");

    btn1 = ctrl_create_button(wh1, 8, 8, 80, 24, "Old", (ctrl_click_fn)0);
    TEST_ASSERT(btn1 >= 0, "create old button");
    btn1_gen = ctrl_get_generation(wh1, btn1);

    ui_access_rebuild_tree();
    win1_id = ui_access_find_window_node(wh1, gen1);
    btn1_id = ui_access_find_control_node(wh1, gen1, btn1, btn1_gen);
    TEST_ASSERT(win1_id != UI_NODE_ID_NONE && btn1_id != UI_NODE_ID_NONE, "initial IDs valid");

    wm_destroy_window(wh1);
    wh2 = wm_test_create_window_ex("Second", 40, 40, 240, 160, WM_DEFAULT_FLAGS);
    TEST_ASSERT_EQ(wh2, wh1, "WM reused lowest free handle slot");
    gen2 = wm_get_window_generation(wh2);
    TEST_ASSERT(gen2 > gen1, "WM generation advanced on reuse");

    /* Stale snapshot carrying gen1 MUST fail WITHOUT erasing new gen2 controls */
    btn2 = ctrl_create_button(wh2, 10, 10, 80, 24, "Live", (ctrl_click_fn)0);
    TEST_ASSERT(btn2 >= 0, "create live replacement button");
    TEST_ASSERT_EQ(ctrl_snapshot_window(wh2, gen1, &cw_snap), -1, "stale gen1 snapshot rejected");
    TEST_ASSERT_EQ(ctrl_snapshot_window(wh2, gen2, &cw_snap), 0, "live gen2 controls still intact");
    TEST_ASSERT_EQ(cw_snap.count, 1, "gen2 control count intact after stale snapshot");

    ui_access_rebuild_tree();
    win2_id = ui_access_find_window_node(wh2, gen2);
    TEST_ASSERT(win2_id != UI_NODE_ID_NONE && win2_id != win1_id, "new window got fresh node ID");

    TEST_ASSERT_EQ(ui_access_get_node(win1_id, &tmp), UI_ACCESS_ERR_STALE_HANDLE, "stale window ID");
    TEST_ASSERT_EQ(ui_access_get_node(btn1_id, &tmp), UI_ACCESS_ERR_STALE_HANDLE, "stale control ID");
    TEST_ASSERT_EQ(ui_access_get_node(999999u, &tmp), UI_ACCESS_ERR_NOT_FOUND, "unknown ID");
    TEST_ASSERT_EQ(ui_access_get_node(UI_NODE_ID_NONE, &tmp), UI_ACCESS_ERR_INVALID, "zero ID");

    uia_test_teardown();
}

/* 3. Single focus owner, UI_STATE_ACTIVE, minimize/restore, dialog, undecorated actions, foreground refresh */
static void test_uia_focus_minimize_dialog_and_actions(void)
{
    int w1, w2, dlg, undec;
    uint32_t g1, g2, gd, gu;
    int tb1, btn_dis;
    uint32_t tb1_gen, btn_dis_gen;
    ui_node_id_t w1_id, tb1_id, dis_id, w2_id, dlg_id, undec_id;
    ui_node_t node;

    uia_test_setup();
    memset(&node, 0, sizeof(node));

    w1 = wm_test_create_window_ex("Gallery", 10, 10, 300, 200, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("Cmd", 60, 60, 300, 200, WM_DEFAULT_FLAGS);
    dlg = wm_test_create_window_ex("About", 90, 90, 220, 140,
                                   WM_FLAG_VISIBLE | WM_FLAG_DECORATED | WM_FLAG_DIALOG);
    undec = wm_test_create_window_ex("Frameless", 120, 120, 200, 120,
                                     WM_FLAG_VISIBLE | WM_FLAG_RESIZABLE);
    TEST_ASSERT(w1 >= 0 && w2 >= 0 && dlg >= 0 && undec >= 0, "create test windows");
    if (w1 < 0 || w2 < 0 || dlg < 0 || undec < 0) {
        uia_test_teardown();
        return;
    }
    g1 = wm_get_window_generation(w1);
    g2 = wm_get_window_generation(w2);
    gd = wm_get_window_generation(dlg);
    gu = wm_get_window_generation(undec);

    tb1 = ctrl_create_textbox(w1, 10, 10, 160, 24);
    btn_dis = ctrl_create_button(w1, 10, 44, 80, 24, "Disabled", (ctrl_click_fn)0);
    TEST_ASSERT(tb1 >= 0 && btn_dis >= 0, "create controls in w1");
    tb1_gen = ctrl_get_generation(w1, tb1);
    btn_dis_gen = ctrl_get_generation(w1, btn_dis);
    ctrl_set_accessible_name(w1, tb1, "Gallery Input");
    ctrl_set_enabled(w1, btn_dis, 0);
    ctrl_set_focus(w1, tb1);

    wm_test_set_focused(w1);
    ui_access_rebuild_tree();
    w1_id    = ui_access_find_window_node(w1, g1);
    tb1_id   = ui_access_find_control_node(w1, g1, tb1, tb1_gen);
    dis_id   = ui_access_find_control_node(w1, g1, btn_dis, btn_dis_gen);
    w2_id    = ui_access_find_window_node(w2, g2);
    dlg_id   = ui_access_find_window_node(dlg, gd);
    undec_id = ui_access_find_window_node(undec, gu);

    if (ui_access_get_node(tb1_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "tb1 focused while w1 active");
    } else {
        TEST_ASSERT(0, "get tb1");
    }
    if (ui_access_get_node(w1_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_ACTIVE) != 0u, "w1 is active");
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "w1 not also focused when child is");
    } else {
        TEST_ASSERT(0, "get w1");
    }
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb1_id, "focused node is tb1");

    if (ui_access_get_node(dis_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(node.fg_color, CTRL_COLOR_TEXT_DIM, "disabled button fg");
        TEST_ASSERT_EQ(node.bg_color, CTRL_COLOR_BG_DISABLED, "disabled button bg");
        TEST_ASSERT((node.states & UI_STATE_FOCUSABLE) == 0u, "disabled button not focusable");
        TEST_ASSERT((node.actions & (UI_ACTION_FOCUS | UI_ACTION_PRESS)) == 0u,
                    "disabled button advertises no focus/press action");
    } else {
        TEST_ASSERT(0, "get disabled button");
    }

    if (ui_access_get_node(dlg_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(node.role, UI_ROLE_DIALOG, "dialog role");
        TEST_ASSERT((node.states & UI_STATE_MODAL) == 0u, "dialog is not modal");
        TEST_ASSERT((node.actions & (UI_ACTION_MINIMIZE | UI_ACTION_MAXIMIZE)) == 0u,
                    "dialog has no minimize/maximize");
    } else {
        TEST_ASSERT(0, "get dialog");
    }

    /* Undecorated resizable window still advertises minimize/maximize matching WM policy */
    if (ui_access_get_node(undec_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.actions & (UI_ACTION_MINIMIZE | UI_ACTION_MAXIMIZE)) ==
                    (UI_ACTION_MINIMIZE | UI_ACTION_MAXIMIZE),
                    "undecorated resizable window supports minimize/maximize");
    } else {
        TEST_ASSERT(0, "get undecorated window");
    }

    /* Switch WM focus to w2 (which has a focused textbox), then refresh ONLY former
     * foreground window w1 -> w2's focused textbox MUST win over w2 itself. */
    {
        int tb2 = ctrl_create_textbox(w2, 10, 10, 140, 24);
        uint32_t tb2_gen;
        ui_node_id_t tb2_id;
        TEST_ASSERT(tb2 >= 0, "create textbox in w2");
        if (tb2 >= 0) {
            tb2_gen = ctrl_get_generation(w2, tb2);
            ctrl_set_accessible_name(w2, tb2, "Cmd Input");
            ctrl_set_focus(w2, tb2);
            ui_access_rebuild_window(w2);
            tb2_id = ui_access_find_control_node(w2, g2, tb2, tb2_gen);

            wm_test_set_focused(w2);
            ui_access_rebuild_window(w1);
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb2_id,
                           "refreshing former foreground w1 reconciles focus onto w2's textbox");
            if (ui_access_get_node(w2_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & UI_STATE_ACTIVE) != 0u, "w2 active");
                TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "w2 not also focused");
            }
            if (ui_access_get_node(tb2_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "tb2 focused");
            }
            if (ui_access_get_node(tb1_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "tb1 lost focus");
            }

            /* Publish disabled tb2 in B first, then re-enable + focus tb2 and refresh ONLY A */
            ctrl_set_enabled(w2, tb2, 0);
            ctrl_set_focus(w2, tb2); /* explicit focus on disabled control must be rejected */
            TEST_ASSERT_EQ(ctrl_has_focused_control(w2), 0, "ctrl_set_focus rejected disabled tb2");
            ui_access_rebuild_window(w2); /* publish disabled tb2 node */
            ui_access_rebuild_window(w1);
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_id,
                           "refreshing A dropped disabled tb2 focus and fell back to w2");

            /* Re-enabling and focusing tb2 in B, then refreshing ONLY A MUST select tb2 */
            ctrl_set_enabled(w2, tb2, 1);
            ctrl_set_focus(w2, tb2);
            ui_access_rebuild_window(w1);
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb2_id,
                           "refreshing A promoted newly re-enabled focused tb2 in B");
            if (ui_access_get_node(tb2_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & (UI_STATE_ENABLED | UI_STATE_FOCUSED)) ==
                            (UI_STATE_ENABLED | UI_STATE_FOCUSED), "tb2 enabled and focused");
            }

            /* Minimize B, publish, then restore + focus B and refresh ONLY A -> B & tb2 focused */
            wm_minimize(w2);
            ui_access_rebuild_window(w2);
            wm_restore(w2);
            wm_test_set_focused(w2);
            ui_access_rebuild_window(w1);
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb2_id,
                           "refreshing A after restoring minimized B recovers tb2 focus");

            /* Clicking a label in w2 while tb2 is focused preserves tb2; after clearing focus,
             * clicking or focusing the label leaves no control focused. */
            {
                int lbl2 = ctrl_create_label(w2, 10, 50, 120, 20, "Static", CTRL_COLOR_TEXT);
                if (lbl2 >= 0) {
                    (void)ctrl_handle_mouse(w2, 20, 58, 0x01);
                    (void)ctrl_handle_mouse(w2, 20, 58, 0x00);
                    ctrl_set_focus(w2, lbl2);
                    TEST_ASSERT_EQ(ctrl_has_focused_control(w2), 1,
                                   "rejecting label preserved existing tb2 focus");

                    ctrl_set_focus(w2, -1);
                    (void)ctrl_handle_mouse(w2, 20, 58, 0x01);
                    (void)ctrl_handle_mouse(w2, 20, 58, 0x00);
                    ctrl_set_focus(w2, lbl2);
                    TEST_ASSERT_EQ(ctrl_has_focused_control(w2), 0,
                                   "label cannot acquire focus from empty state");
                    ui_access_rebuild_window(w1);
                    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_id,
                                   "partial rebuild does not focus label");
                }
            }

            /* Recreating B's controls across 2 generations and refreshing A retires old IDs cleanly */
            {
                int round_k;
                ui_node_id_t prev_tb_id = tb2_id;
                for (round_k = 0; round_k < 2; round_k++) {
                    int tb2_new;
                    uint32_t tb2n_gen;
                    ui_node_id_t tb2n_id;
                    ctrl_destroy_all(w2);
                    tb2_new = ctrl_create_textbox(w2, 10, 10, 140, 24);
                    TEST_ASSERT(tb2_new >= 0, "recreate B textbox");
                    if (tb2_new < 0)
                        break;
                    tb2n_gen = ctrl_get_generation(w2, tb2_new);
                    ctrl_set_focus(w2, tb2_new);
                    ui_access_rebuild_window(w1);
                    tb2n_id = ui_access_find_control_node(w2, g2, tb2_new, tb2n_gen);
                    TEST_ASSERT(tb2n_id != UI_NODE_ID_NONE && tb2n_id != prev_tb_id,
                                "new B control published on A refresh");
                    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb2n_id,
                                   "new B control focused on A refresh");
                    TEST_ASSERT_EQ(ui_access_get_node(prev_tb_id, &node), UI_ACCESS_ERR_STALE_HANDLE,
                                   "obsolete B control retired on A refresh");
                    prev_tb_id = tb2n_id;
                }
            }

            /* Brand-new foreground window w3 focused BEFORE ever being published -> refreshing w1
             * constructs w3 and its focused textbox transactionally. */
            {
                int w3 = wm_test_create_window_ex("BrandNew", 140, 140, 220, 140, WM_DEFAULT_FLAGS);
                TEST_ASSERT(w3 >= 0, "create brand-new w3");
                if (w3 >= 0) {
                    uint32_t g3 = wm_get_window_generation(w3);
                    int tb3 = ctrl_create_textbox(w3, 8, 8, 120, 24);
                    TEST_ASSERT(tb3 >= 0, "create tb3 in brand-new w3");
                    if (tb3 >= 0) {
                        uint32_t tb3_gen = ctrl_get_generation(w3, tb3);
                        ui_node_id_t tb3_id;
                        ctrl_set_focus(w3, tb3);
                        wm_test_set_focused(w3);
                        ui_access_rebuild_window(w1);
                        tb3_id = ui_access_find_control_node(w3, g3, tb3, tb3_gen);
                        TEST_ASSERT(tb3_id != UI_NODE_ID_NONE, "unseen w3 textbox published on w1 refresh");
                        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb3_id,
                                       "unseen w3 textbox focused on w1 refresh");
                    }
                    wm_destroy_window(w3);
                }
            }
        }
    }

    /* Minimize w1 -> offscreen + restore action; restore -> visible again */
    wm_minimize(w1);
    ui_access_rebuild_window(w1);
    if (ui_access_get_node(w1_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_MINIMIZED) != 0u, "w1 minimized");
        TEST_ASSERT((node.actions & UI_ACTION_RESTORE) != 0u, "w1 restore action");
    }
    wm_restore(w1);
    wm_test_set_focused(w1);
    ui_access_rebuild_tree();
    if (ui_access_get_node(tb1_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_VISIBLE) != 0u, "restored tb1 visible");
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "restored tb1 focused");
    }

    uia_test_teardown();
}

static int s_overlap_low_hits;
static int s_overlap_top_hits;

static void on_overlap_low_click(int ctrl_id, int window_handle)
{
    (void)ctrl_id;
    (void)window_handle;
    s_overlap_low_hits++;
}

static void on_overlap_top_click(int ctrl_id, int window_handle)
{
    (void)ctrl_id;
    (void)window_handle;
    s_overlap_top_hits++;
}

/* 4. TextBox accessible name stays stable while value and caret change */
static void test_uia_textbox_name_stable_across_value_edits(void)
{
    int wh, tb;
    uint32_t wgen, tb_gen;
    ui_node_id_t tb_id;
    ui_node_t node;

    uia_test_setup();
    memset(&node, 0, sizeof(node));

    wh = wm_test_create_window_ex("Form", 10, 10, 300, 180, WM_DEFAULT_FLAGS);
    if (wh < 0) {
        TEST_ASSERT(0, "create form window");
        uia_test_teardown();
        return;
    }
    wgen = wm_get_window_generation(wh);
    tb = ctrl_create_textbox(wh, 12, 12, 200, 26);
    tb_gen = ctrl_get_generation(wh, tb);
    ctrl_set_accessible_name(wh, tb, "Username");
    ctrl_set_focus(wh, tb);
    wm_test_set_focused(wh);

    ui_access_rebuild_tree();
    tb_id = ui_access_find_control_node(wh, wgen, tb, tb_gen);
    if (ui_access_get_node(tb_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(strcmp(node.name, "Username"), 0, "name set when empty");
        TEST_ASSERT_EQ(strcmp(node.value.text, ""), 0, "value initially empty");
    } else {
        TEST_ASSERT(0, "get empty textbox");
    }

    ctrl_handle_key(wh, 'a');
    ctrl_handle_key(wh, 'b');
    ctrl_handle_key(wh, 'c');
    ui_access_rebuild_tree();

    if (ui_access_get_node(tb_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(strcmp(node.name, "Username"), 0, "name unchanged after typing");
        TEST_ASSERT_EQ(strcmp(node.value.text, "abc"), 0, "value updated");
        TEST_ASSERT_EQ(node.value.caret_pos, 3u, "caret position tracked");
    } else {
        TEST_ASSERT(0, "get edited textbox");
    }

    /* Safe copy API + disabled textbox rejects keyboard input and clears focus */
    {
        char copy_buf[32];
        memset(copy_buf, 0, sizeof(copy_buf));
        TEST_ASSERT_EQ(ctrl_copy_text(wh, tb, copy_buf, sizeof(copy_buf)), 3, "ctrl_copy_text len");
        TEST_ASSERT_EQ(strcmp(copy_buf, "abc"), 0, "ctrl_copy_text content");

        ctrl_set_enabled(wh, tb, 0);
        TEST_ASSERT_EQ(ctrl_has_focused_control(wh), 0, "disabling textbox cleared focus");
        TEST_ASSERT_EQ(ctrl_handle_key(wh, 'z'), 0, "disabled textbox rejects key input");
        memset(copy_buf, 0, sizeof(copy_buf));
        TEST_ASSERT_EQ(ctrl_copy_text(wh, tb, copy_buf, sizeof(copy_buf)), 3, "text len unchanged");
        TEST_ASSERT_EQ(strcmp(copy_buf, "abc"), 0, "disabled textbox text unchanged");
    }

    /* Overlapping buttons: click dispatches only top-most button, leaves none stuck pressed */
    {
        int b_low, b_top;
        uint32_t blow_gen, btop_gen;
        ui_node_id_t blow_id, btop_id;
        s_overlap_low_hits = 0;
        s_overlap_top_hits = 0;
        b_low = ctrl_create_button(wh, 10, 60, 80, 24, "Low", on_overlap_low_click);
        b_top = ctrl_create_button(wh, 10, 60, 80, 24, "Top", on_overlap_top_click);
        TEST_ASSERT(b_low >= 0 && b_top >= 0, "create overlapping buttons");
        if (b_low >= 0 && b_top >= 0) {
            blow_gen = ctrl_get_generation(wh, b_low);
            btop_gen = ctrl_get_generation(wh, b_top);
            (void)ctrl_handle_mouse(wh, 20, 70, 0x01);
            (void)ctrl_handle_mouse(wh, 20, 70, 0x00);
            TEST_ASSERT_EQ(s_overlap_top_hits, 1, "top overlapping button dispatched");
            TEST_ASSERT_EQ(s_overlap_low_hits, 0, "lower overlapping button not dispatched");
            ui_access_rebuild_window(wh);
            blow_id = ui_access_find_control_node(wh, wgen, b_low, blow_gen);
            btop_id = ui_access_find_control_node(wh, wgen, b_top, btop_gen);
            if (ui_access_get_node(blow_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & UI_STATE_PRESSED) == 0u, "lower overlapping btn not stuck pressed");
            }
            if (ui_access_get_node(btop_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT((node.states & UI_STATE_PRESSED) == 0u, "top overlapping btn not stuck pressed");
            }
        }
    }

    /* Shortening a horizontally scrolled textbox via ctrl_set_text or repeated Backspace
     * must pull scroll_offset back so nonempty text never renders blank; exact-width
     * unfocused first-click must place caret inside visible text. */
    {
        int tb_sc = ctrl_create_textbox(wh, 10, 140, 60, 24);
        TEST_ASSERT(tb_sc >= 0, "create narrow scrolled textbox");
        if (tb_sc >= 0) {
            struct ctrl_window snap;
            int idx;
            uint32_t k;
            char buf[64];

            ctrl_set_focus(wh, tb_sc);
            ctrl_set_text(wh, tb_sc, "0123456789ABCDEFGHIJ");
            ctrl_draw(wh, tb_sc);

            /* Replacing with short nonempty string resets scroll_offset so text is visible */
            ctrl_set_text(wh, tb_sc, "Hi");
            ctrl_draw(wh, tb_sc);
            memset(&snap, 0, sizeof(snap));
            TEST_ASSERT_EQ(ctrl_snapshot_window(wh, wgen, &snap), 0, "snapshot after short replace");
            {
                int found_idx = -1;
                for (idx = 0; idx < snap.count; idx++) {
                    if (snap.controls[idx].id == tb_sc) {
                        found_idx = idx;
                        break;
                    }
                }
                TEST_ASSERT(found_idx >= 0, "found tb_sc after short replace");
                if (found_idx >= 0) {
                    TEST_ASSERT_EQ(snap.controls[found_idx].data.textbox.scroll_offset, 0u,
                                   "short replacement reset scroll_offset to 0");
                    TEST_ASSERT_EQ(snap.controls[found_idx].data.textbox.text_len, 2u,
                                   "short replacement text_len == 2");
                }
            }

            /* Repeated Backspace from horizontally scrolled state pulls viewport leftward */
            ctrl_set_text(wh, tb_sc, "0123456789ABCDEFGHIJ");
            ctrl_draw(wh, tb_sc);
            for (k = 0; k < 18u; k++)
                (void)ctrl_handle_key(wh, '\b');
            ctrl_draw(wh, tb_sc);
            memset(&snap, 0, sizeof(snap));
            TEST_ASSERT_EQ(ctrl_snapshot_window(wh, wgen, &snap), 0, "snapshot after backspaces");
            {
                int found_idx = -1;
                for (idx = 0; idx < snap.count; idx++) {
                    if (snap.controls[idx].id == tb_sc) {
                        found_idx = idx;
                        break;
                    }
                }
                TEST_ASSERT(found_idx >= 0, "found tb_sc after backspaces");
                if (found_idx >= 0) {
                    TEST_ASSERT_EQ(snap.controls[found_idx].data.textbox.text_len, 2u,
                                   "backspace reduced text_len to 2");
                    TEST_ASSERT_EQ(snap.controls[found_idx].data.textbox.scroll_offset, 0u,
                                   "backspace pulled scroll_offset back to reveal remaining text");
                }
            }

            /* Measured exact-width unfocused draw + first-click near right edge + insert 'Z':
             * assert exact caret placement ("ABCDEFGHZ") and that redundant same-control focus
             * does not advance WM's input focus revision (preserving queued keystrokes). */
            {
                ttf_font_t *tbf = ttf_get(FONT_UI, 14);
                int mw = tbf ? ttf_measure_width(tbf, "ABCDEFGH") : 56;
                uint32_t exact_w = (uint32_t)((mw > 0 ? mw : 56) + 8);
                int tb_ex = ctrl_create_textbox(wh, 10, 170, exact_w, 24);
                int32_t fw = -1;
                uint32_t fg = 0u, rev_a = 0u, rev_b = 0u;
                TEST_ASSERT(tb_ex >= 0, "create measured exact-width textbox");
                if (tb_ex >= 0) {
                    ctrl_set_focus(wh, -1);
                    ctrl_set_text(wh, tb_ex, "ABCDEFGH");
                    ctrl_draw(wh, tb_ex);
                    (void)ctrl_handle_mouse(wh, 10 + (int32_t)exact_w - 5, 170 + 12, 0x01);
                    (void)ctrl_handle_mouse(wh, 10 + (int32_t)exact_w - 5, 170 + 12, 0x00);
                    TEST_ASSERT_EQ(ctrl_handle_key(wh, 'Z'), 1, "exact-width first-click accepts key");
                    TEST_ASSERT_EQ(ctrl_copy_text(wh, tb_ex, buf, sizeof(buf)), 9,
                                   "exact-width first-click len == 9");
                    TEST_ASSERT_EQ(strcmp(buf, "ABCDEFGHZ"), 0,
                                   "exact-width first-click inserted Z at exact end caret");

                    /* Redundant ctrl_set_focus and same-caret click must NOT bump WM focus_rev */
                    wm_snapshot_focused_target(&fw, &fg, &rev_a);
                    ctrl_set_focus(wh, tb_ex);
                    wm_snapshot_focused_target(&fw, &fg, &rev_b);
                    TEST_ASSERT_EQ(rev_b, rev_a,
                                   "redundant ctrl_set_focus preserved WM input focus_rev");
                    /* Draw first: the click is resolved against the displayed viewport, and only
                     * a draw scrolls it to the caret after the typed 'Z'. */
                    ctrl_draw(wh, tb_ex);
                    (void)ctrl_handle_mouse(wh, 10 + (int32_t)exact_w - 5, 170 + 12, 0x01);
                    (void)ctrl_handle_mouse(wh, 10 + (int32_t)exact_w - 5, 170 + 12, 0x00);
                    wm_snapshot_focused_target(&fw, &fg, &rev_b);
                    TEST_ASSERT_EQ(rev_b, rev_a,
                                   "redundant same-textbox click preserved WM input focus_rev");
                    /* A click that does move the caret must advance it, once. */
                    (void)ctrl_handle_mouse(wh, 10 + 4, 170 + 12, 0x01);
                    (void)ctrl_handle_mouse(wh, 10 + 4, 170 + 12, 0x00);
                    wm_snapshot_focused_target(&fw, &fg, &rev_b);
                    TEST_ASSERT_EQ(rev_b, rev_a + 1u,
                                   "caret-moving click advanced WM input focus_rev");
                    ctrl_destroy(wh, tb_ex);
                }
            }
        }
    }

    /* Scrollbar UINT32_MAX range safety (no 32-bit overflow or int32 truncation) */
    {
        int sb_max = ctrl_create_scrollbar(wh, 220, 10, 16, 120, CTRL_SCROLLBAR_VERT,
                                           0xFFFFFFFFu, 1u);
        TEST_ASSERT(sb_max >= 0, "create UINT32_MAX scrollbar");
        if (sb_max >= 0) {
            uint32_t sbm_gen = ctrl_get_generation(wh, sb_max);
            ui_node_id_t sbm_id;
            ctrl_set_scroll_pos(wh, sb_max, 0x80000000u);
            ui_access_rebuild_window(wh);
            sbm_id = ui_access_find_control_node(wh, wgen, sb_max, sbm_gen);
            if (ui_access_get_node(sbm_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT_EQ(node.value.min_val, (int64_t)0, "UINT32_MAX scrollbar min_val 0");
                TEST_ASSERT_EQ(node.value.max_val, (int64_t)0xFFFFFFFFu, "UINT32_MAX scrollbar max_val intact");
                TEST_ASSERT_EQ(node.value.int_val, (int64_t)0x80000000u, "UINT32_MAX scrollbar pos intact");
            } else {
                TEST_ASSERT(0, "get UINT32_MAX scrollbar node");
            }

            /* Start thumb drag, disable scrollbar, drag further -> value MUST NOT change */
            ctrl_set_scroll_pos(wh, sb_max, 0u);
            (void)ctrl_handle_mouse(wh, 228, 16, 0x01); /* press on top thumb */
            ctrl_set_enabled(wh, sb_max, 0);
            (void)ctrl_handle_mouse(wh, 228, 100, 0x01); /* drag while disabled */
            (void)ctrl_handle_mouse(wh, 228, 100, 0x00);
            TEST_ASSERT_EQ(ctrl_get_scroll_pos(wh, sb_max), 0u,
                           "disabled scrollbar canceled active drag");
        }
    }

    uia_test_teardown();
}

/* Concurrent teardown synchronization harness for overlapping callback drain test */
typedef struct {
    int32_t  win_handle;
    uint32_t win_gen;
    atomic_t entered;
    atomic_t release;
    atomic_t unreg_done;
    int      unreg_rc;
    uint32_t calls;
} uia_drain_sync_t;

static int uia_blocking_provider(int32_t window_handle, uint32_t window_gen,
                                 ui_text_surface_snapshot_t *out, void *ctx)
{
    uia_drain_sync_t *s = (uia_drain_sync_t *)ctx;
    uint32_t spins;

    (void)window_handle;
    (void)window_gen;
    if (!s || !out)
        return -1;
    s->calls++;
    atomic_set(&s->entered, 1);
    for (spins = 0u; spins < 50000u && atomic_read(&s->release) == 0; spins++)
        yield();
    memset(out, 0, sizeof(*out));
    memcpy(out->name, "DrainSurface", 13);
    out->x = 80;
    out->y = 80;
    out->w = 200;
    out->h = 100;
    return 0;
}

static void uia_rebuild_worker(void *arg)
{
    uia_drain_sync_t *s = (uia_drain_sync_t *)arg;
    (void)ui_access_rebuild_window(s->win_handle);
}

static void uia_unreg_worker(void *arg)
{
    uia_drain_sync_t *s = (uia_drain_sync_t *)arg;
    s->unreg_rc = ui_access_unregister_text_provider(s->win_handle, s->win_gen);
    atomic_set(&s->unreg_done, 1);
}

/* 5. Text-surface provider: single-window refresh, transient failure, self-unregister/replace, lifecycle */
typedef struct {
    const char *text;
    uint32_t    caret_row;
    uint32_t    caret_col;
    int         should_fail;
    int         attempt_reenter;
    int         self_unregister;
    int         self_replace;
    int         test_irql_in_flight;
    int         irql_unreg_rc;
    int         irql_reg_rc;
    int         mutate_geometry;
    int         mutate_ctrl_once;
    int         mutate_ctrl_id;
    void       *replace_ctx;
    uint32_t    call_count;
} mock_term_state_t;

static int mock_term_provider(int32_t window_handle, uint32_t window_gen,
                              ui_text_surface_snapshot_t *out, void *ctx)
{
    mock_term_state_t *st = (mock_term_state_t *)ctx;
    uint32_t i = 0;

    if (!out || !st)
        return -1;
    st->call_count++;
    if (st->attempt_reenter)
        (void)ui_access_rebuild_tree();
    if (st->mutate_ctrl_once) {
        st->mutate_ctrl_once = 0;
        ctrl_set_text(window_handle, st->mutate_ctrl_id, "MutatedDuringCapture");
    }
    if (st->mutate_geometry) {
        /* Mutate window bounds on every capture to trigger coherence retry abort */
        wm_resize_window(window_handle, 400u + (st->call_count % 7u) * 10u, 300u);
    }
    if (st->test_irql_in_flight) {
        KIRQL old_irql = PASSIVE_LEVEL;
        st->test_irql_in_flight = 0;
        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        st->irql_unreg_rc = ui_access_unregister_text_provider(window_handle, window_gen);
        st->irql_reg_rc = ui_access_register_text_provider(window_handle, window_gen,
                                                           mock_term_provider, UIA_NO_RANGE, ctx);
        KeLowerIrql(old_irql);
    }
    if (st->self_unregister) {
        st->self_unregister = 0;
        ui_access_unregister_text_provider(window_handle, window_gen);
        return 0;
    }
    if (st->self_replace) {
        st->self_replace = 0;
        (void)ui_access_register_text_provider(window_handle, window_gen,
                                               mock_term_provider, UIA_NO_RANGE, st->replace_ctx);
        return 0;
    }
    if (st->should_fail)
        return -1;

    memset(out, 0, sizeof(*out));
    memcpy(out->name, "Command Prompt", 15);
    memcpy(out->inventory_id, "shell.cmd.text_surface", 23);
    out->x = 50;
    out->y = 82;
    out->w = 640;
    out->h = 400;
    out->fg_color = 0xFFCCCCCCu;
    out->bg_color = 0xFF0C0C0Cu;
    out->caret_row = st->caret_row;
    out->caret_col = st->caret_col;
    out->rows = 25;
    out->cols = 80;
    while (st->text[i] != '\0' && i + 1u < UI_ACCESS_VALUE_MAX) {
        out->text[i] = st->text[i];
        i++;
    }
    out->text[i] = '\0';
    return 0;
}

static void test_uia_text_surface_provider_and_lifecycle(void)
{
    int w1, w2;
    uint32_t g1, g2;
    mock_term_state_t ts1 = { "C:\\> dir", 0u, 8u, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, (void *)0, 0u };
    mock_term_state_t ts1_new = { "Replaced", 0u, 8u, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, (void *)0, 0u };
    mock_term_state_t ts2 = { "Other", 0u, 5u, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, (void *)0, 0u };
    ui_node_id_t surf1, surf_rep, surf_reopen;
    ui_node_t node;
    uint32_t ts2_calls_before;

    uia_test_setup();
    memset(&node, 0, sizeof(node));

    w1 = wm_test_create_window_ex("Command Prompt", 50, 50, 640, 400, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("Other Terminal", 80, 80, 400, 300, WM_DEFAULT_FLAGS);
    if (w1 < 0 || w2 < 0) {
        TEST_ASSERT(0, "create terminal windows");
        uia_test_teardown();
        return;
    }
    g1 = wm_get_window_generation(w1);
    g2 = wm_get_window_generation(w2);
    wm_test_set_focused(w1);
    TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1, mock_term_provider, UIA_NO_RANGE, &ts1),
                   UI_ACCESS_OK, "register text provider 1");
    TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2, mock_term_provider, UIA_NO_RANGE, &ts2),
                   UI_ACCESS_OK, "register text provider 2");

    ui_access_rebuild_tree();
    surf1 = ui_access_find_text_surface_node(w1, g1);
    TEST_ASSERT(surf1 != UI_NODE_ID_NONE, "text surface 1 created");
    if (ui_access_get_node(surf1, &node) == UI_ACCESS_OK) {
        TEST_ASSERT_EQ(node.role, UI_ROLE_TEXT_SURFACE, "role is text_surface");
        TEST_ASSERT_EQ(strcmp(node.inventory_id, "shell.cmd.text_surface"), 0, "owned inventory_id");
        TEST_ASSERT_EQ(strcmp(node.value.text, "C:\\> dir"), 0, "surface text matches");
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "focused when cmd window focused");
    } else {
        TEST_ASSERT(0, "get text surface");
    }

    /* Single-window refresh on w1 MUST NOT invoke w2's provider; reentrant rebuild safe */
    ts2_calls_before = ts2.call_count;
    ts1.text = "C:\\> ver";
    ts1.attempt_reenter = 1;
    ui_access_rebuild_window(w1);
    ts1.attempt_reenter = 0;
    TEST_ASSERT_EQ(ts2.call_count, ts2_calls_before, "rebuild_window did not invoke unrelated provider");
    TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), surf1, "surface ID stable on refresh");

    /* Transient failure preserves same ID with UNAVAILABLE | OFFSCREEN; recovery restores it */
    ts1.should_fail = 1;
    ui_access_rebuild_window(w1);
    TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), surf1, "ID preserved on transient failure");
    if (ui_access_get_node(surf1, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_UNAVAILABLE) != 0u, "marked unavailable");
        TEST_ASSERT((node.states & UI_STATE_OFFSCREEN) != 0u, "marked offscreen");
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "not focused while unavailable");
    } else {
        TEST_ASSERT(0, "get unavailable text surface");
    }
    {
        char rbuf[64];
        uint32_t rlen = 0u, rcr = 0u, rcc = 0u, rtr = 0u;
        TEST_ASSERT_EQ(ui_access_read_text_range(surf1, 0u, 1u, rbuf, sizeof(rbuf),
                                                 &rlen, &rcr, &rcc, &rtr),
                       UI_ACCESS_ERR_NOT_FOUND, "unavailable surface rejects inline range read");
    }
    ts1.should_fail = 0;
    ts1.text = "RecoveredPrompt";
    ui_access_rebuild_window(w1);
    if (ui_access_get_node(surf1, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_UNAVAILABLE) == 0u, "recovered from unavailable");
        TEST_ASSERT((node.states & UI_STATE_VISIBLE) != 0u, "visible again");
    } else {
        TEST_ASSERT(0, "get recovered text surface");
    }
    {
        char rbuf[64];
        uint32_t rlen = 0u, rcr = 0u, rcc = 0u, rtr = 0u;
        int rrc = ui_access_read_text_range(surf1, 0u, 1u, rbuf, sizeof(rbuf),
                                            &rlen, &rcr, &rcc, &rtr);
        TEST_ASSERT_EQ(rrc, UI_ACCESS_OK, "recovered surface allows inline range read");
        if (rrc == UI_ACCESS_OK)
            TEST_ASSERT_EQ(strcmp(rbuf, "RecoveredPrompt"), 0, "recovered range read returns fresh text");
    }

    /* Self-replacement inside callback completes without deadlocking and gets a fresh reg_gen ID */
    ts1.self_replace = 1;
    ts1.replace_ctx = &ts1_new;
    ui_access_rebuild_window(w1);
    ui_access_rebuild_window(w1);
    surf_rep = ui_access_find_text_surface_node(w1, g1);
    TEST_ASSERT(surf_rep != UI_NODE_ID_NONE && surf_rep != surf1, "replaced provider got fresh ID");
    TEST_ASSERT_EQ(ui_access_get_node(surf1, &node), UI_ACCESS_ERR_STALE_HANDLE, "old surface stale after replace");

    /* Self-unregister inside callback completes without deadlocking and retires surface */
    ts1_new.self_unregister = 1;
    ui_access_rebuild_window(w1);
    TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), UI_NODE_ID_NONE,
                   "self-unregistered provider retired surface");
    TEST_ASSERT_EQ(ui_access_get_node(surf_rep, &node), UI_ACCESS_ERR_STALE_HANDLE,
                   "retired surface ID is stale");

    /* Re-register on same window MUST NOT resurrect previously stale ID */
    TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1, mock_term_provider, UIA_NO_RANGE, &ts1),
                   UI_ACCESS_OK, "re-register provider");
    ui_access_rebuild_window(w1);
    surf_reopen = ui_access_find_text_surface_node(w1, g1);
    TEST_ASSERT(surf_reopen != UI_NODE_ID_NONE && surf_reopen != surf1 && surf_reopen != surf_rep,
                "re-registered surface has fresh ID (no resurrection)");

    /* Provider mutating a control during capture triggers retry and publishes updated text */
    {
        int lbl_m = ctrl_create_label(w1, 4, 4, 120, 16, "BeforeMutate", CTRL_COLOR_TEXT);
        if (lbl_m >= 0) {
            uint32_t lbl_gen = ctrl_get_generation(w1, lbl_m);
            ui_node_id_t lbl_id;
            ts1.mutate_ctrl_once = 1;
            ts1.mutate_ctrl_id = lbl_m;
            ui_access_rebuild_window(w1);
            lbl_id = ui_access_find_control_node(w1, g1, lbl_m, lbl_gen);
            if (ui_access_get_node(lbl_id, &node) == UI_ACCESS_OK) {
                TEST_ASSERT_EQ(strcmp(node.value.text, "MutatedDuringCapture"), 0,
                               "ctrl_rev retry published post-mutation control text");
            } else {
                TEST_ASSERT(0, "get mutated label node");
            }
            ctrl_destroy(w1, lbl_m);
        }
    }

    /* Geometry mutation on every capture aborts BOTH single-window and full rebuilds cleanly */
    {
        uint32_t rev_before = ui_access_get_tree_revision();
        ts1.mutate_geometry = 1;
        (void)ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_get_tree_revision(), rev_before,
                       "single-window incoherent retry exhausted preserved prior rev");
        (void)ui_access_rebuild_tree();
        ts1.mutate_geometry = 0;
        TEST_ASSERT_EQ(ui_access_get_tree_revision(), rev_before,
                       "full-tree incoherent retry exhausted preserved prior rev");
    }

    /* Replacement provider that fails on first capture MUST NOT preserve old provider's content */
    {
        mock_term_state_t ts_fail_rep = { "ShouldNotShow", 0u, 0u, 1, 0, 0, 0, 0, 0, 0, 0, 0, -1, (void *)0, 0u };
        TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1,
                                                        mock_term_provider, UIA_NO_RANGE, &ts_fail_rep),
                       UI_ACCESS_OK, "replace with failing provider");
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), UI_NODE_ID_NONE,
                       "failed replacement did not preserve previous provider surface");
        TEST_ASSERT_EQ(ui_access_get_node(surf_reopen, &node), UI_ACCESS_ERR_STALE_HANDLE,
                       "replaced surface ID is stale");
    }

    /* External unregister + rebuild retires surface cleanly; close + reopen gets fresh ID */
    ui_access_unregister_text_provider(w1, g1);
    ui_access_rebuild_window(w1);
    TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), UI_NODE_ID_NONE,
                   "external unregister + rebuild retired surface");
    TEST_ASSERT_EQ(ui_access_get_node(surf_reopen, &node), UI_ACCESS_ERR_STALE_HANDLE,
                   "externally retired surface is stale");

    wm_destroy_window(w1);
    {
        int w1_new = wm_test_create_window_ex("Command Prompt", 50, 50, 640, 400, WM_DEFAULT_FLAGS);
        uint32_t g1_new = wm_get_window_generation(w1_new);
        ui_node_id_t surf_new;
        TEST_ASSERT_EQ(ui_access_register_text_provider(w1_new, g1_new,
                                                        mock_term_provider, UIA_NO_RANGE, &ts1),
                       UI_ACCESS_OK, "register reopened window provider");
        ui_access_rebuild_tree();
        surf_new = ui_access_find_text_surface_node(w1_new, g1_new);
        TEST_ASSERT(surf_new != UI_NODE_ID_NONE && surf_new != surf_reopen,
                    "reopened window got fresh text surface ID");
        ui_access_unregister_text_provider(w1_new, g1_new);
    }

    /* Move w2, resize + recovery, replace provider, elevated-IRQL unregister rejection, and retire */
    {
        ui_node_id_t surf2_id = ui_access_find_text_surface_node(w2, g2);
        ui_node_t s2_before, s2_after;
        uint32_t ts2_before_move = ts2.call_count;
        KIRQL old_irql = PASSIVE_LEVEL;
        mock_term_state_t ts2_rep = { "ReplacedW2", 0u, 0u, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, (void *)0, 0u };

        memset(&s2_before, 0, sizeof(s2_before));
        memset(&s2_after, 0, sizeof(s2_after));
        TEST_ASSERT(surf2_id != UI_NODE_ID_NONE, "w2 text surface published before dest checks");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_before), UI_ACCESS_OK,
                       "initial w2 text surface lookup must succeed");

        /* In-flight elevated-IRQL unregister/register must fail WITHOUT modifying registration */
        ts2.test_irql_in_flight = 1;
        ts2.irql_unreg_rc = UI_ACCESS_OK;
        ts2.irql_reg_rc = UI_ACCESS_OK;
        ui_access_rebuild_window(w2);
        TEST_ASSERT_EQ(ts2.irql_unreg_rc, UI_ACCESS_ERR_INVALID,
                       "in-flight unregister rejected at DISPATCH_LEVEL");
        TEST_ASSERT_EQ(ts2.irql_reg_rc, UI_ACCESS_ERR_INVALID,
                       "in-flight register rejected at DISPATCH_LEVEL");
        TEST_ASSERT_EQ(ui_access_find_text_surface_node(w2, g2), surf2_id,
                       "in-flight DISPATCH_LEVEL rejection preserved provider registration");
        ts2_before_move = ts2.call_count;

        /* Idle elevated-IRQL unregister/register also rejected without modifying registration */
        KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
        TEST_ASSERT_EQ(ui_access_unregister_text_provider(w2, g2), UI_ACCESS_ERR_INVALID,
                       "unregister rejected at DISPATCH_LEVEL");
        TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2,
                                                        mock_term_provider, UIA_NO_RANGE, &ts2_rep),
                       UI_ACCESS_ERR_INVALID, "register rejected at DISPATCH_LEVEL");
        KeLowerIrql(old_irql);

        /* Move w2, focus w2, refresh ONLY w1 -> cached surface translates without invoking w2 */
        wm_move_window(w2, 110, 130); /* moved by (+30, +50) from (80, 80) */
        wm_test_set_focused(w2);
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ts2.call_count, ts2_before_move,
                       "move + partial refresh did not invoke w2 provider");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_after), UI_ACCESS_OK,
                       "get moved cached text surface");
        TEST_ASSERT_EQ(s2_after.x, s2_before.x + 30, "cached text surface x translated");
        TEST_ASSERT_EQ(s2_after.y, s2_before.y + 50, "cached text surface y translated");

        /* Resize w2, refresh ONLY w1 -> cached surface marked UNAVAILABLE|OFFSCREEN */
        wm_resize_window(w2, 420u, 280u);
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ts2.call_count, ts2_before_move,
                       "resize + partial refresh did not invoke w2 provider");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_after), UI_ACCESS_OK,
                       "get resized cached text surface");
        TEST_ASSERT((s2_after.states & UI_STATE_UNAVAILABLE) != 0u &&
                    (s2_after.states & UI_STATE_OFFSCREEN) != 0u &&
                    (s2_after.states & UI_STATE_VISIBLE) == 0u,
                    "resized destination text surface marked unavailable and offscreen");

        /* Direct rebuild of w2 recovers fresh visible text surface */
        ui_access_rebuild_window(w2);
        TEST_ASSERT(ts2.call_count > ts2_before_move, "direct w2 rebuild invoked provider");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_after), UI_ACCESS_OK,
                       "get recovered w2 text surface");
        TEST_ASSERT((s2_after.states & UI_STATE_VISIBLE) != 0u &&
                    (s2_after.states & UI_STATE_UNAVAILABLE) == 0u,
                    "direct w2 rebuild recovered visible surface");

        /* Replace w2 provider, refresh ONLY w1 -> stale surface from old reg_gen retired */
        TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2,
                                                        mock_term_provider, UIA_NO_RANGE, &ts2_rep),
                       UI_ACCESS_OK, "replace destination w2 provider");
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ts2_rep.call_count, 0u, "partial w1 refresh did not invoke new w2 provider");
        TEST_ASSERT_EQ(ui_access_find_text_surface_node(w2, g2), UI_NODE_ID_NONE,
                       "replaced destination surface retired during w1 refresh");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_after), UI_ACCESS_ERR_STALE_HANDLE,
                       "replaced destination surface ID is stale");

        /* Publish replacement, then unregister w2 and refresh ONLY w1 -> retired cleanly */
        ui_access_rebuild_window(w2);
        surf2_id = ui_access_find_text_surface_node(w2, g2);
        TEST_ASSERT(surf2_id != UI_NODE_ID_NONE, "replacement w2 surface published");
        TEST_ASSERT_EQ(ui_access_unregister_text_provider(w2, g2), UI_ACCESS_OK,
                       "passive-level unregister succeeded");
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_find_text_surface_node(w2, g2), UI_NODE_ID_NONE,
                       "unregistered destination provider retired during w1 refresh");
        TEST_ASSERT_EQ(ui_access_get_node(surf2_id, &s2_after), UI_ACCESS_ERR_STALE_HANDLE,
                       "retired destination text surface ID is stale");

        /* Concurrent multi-thread teardown: hold callback at bounded barrier, verify
         * DISPATCH_LEVEL unregister fails while in flight, passive unregister blocks until
         * callback completes, and subsequent rebuild never invokes retired callback. */
        {
            static uia_drain_sync_t dsync;
            int t_rb, t_un;
            uint32_t spins;
            memset(&dsync, 0, sizeof(dsync));
            dsync.win_handle = w2;
            dsync.win_gen = g2;
            atomic_set(&dsync.entered, 0);
            atomic_set(&dsync.release, 0);
            atomic_set(&dsync.unreg_done, 0);
            dsync.unreg_rc = UI_ACCESS_ERR_INVALID;

            TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2,
                                                            uia_blocking_provider, UIA_NO_RANGE, &dsync),
                           UI_ACCESS_OK, "register blocking drain provider");
            t_rb = kthread_create(uia_rebuild_worker, &dsync, 0u);
            TEST_ASSERT(t_rb >= 0, "spawn rebuild worker for drain test");
            if (t_rb >= 0) {
                for (spins = 0u; spins < 50000u && atomic_read(&dsync.entered) == 0; spins++)
                    yield();
                TEST_ASSERT_EQ(atomic_read(&dsync.entered), 1, "provider callback entered on worker");

                /* While callback is actively in flight, DISPATCH_LEVEL unregister must reject */
                KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
                TEST_ASSERT_EQ(ui_access_unregister_text_provider(w2, g2), UI_ACCESS_ERR_INVALID,
                               "cross-thread in-flight DISPATCH_LEVEL unregister rejected");
                KeLowerIrql(old_irql);

                /* Passive unregister on another thread must block until callback exits */
                t_un = kthread_create(uia_unreg_worker, &dsync, 0u);
                TEST_ASSERT(t_un >= 0, "spawn passive unregister worker");
                if (t_un >= 0) {
                    for (spins = 0u; spins < 16u; spins++)
                        yield();
                    TEST_ASSERT_EQ(atomic_read(&dsync.unreg_done), 0,
                                   "passive unregister waited while callback still in flight");
                    atomic_set(&dsync.release, 1);
                    (void)thread_join(t_rb);
                    (void)thread_join(t_un);
                    TEST_ASSERT_EQ(atomic_read(&dsync.unreg_done), 1, "passive unregister completed after drain");
                    TEST_ASSERT_EQ(dsync.unreg_rc, UI_ACCESS_OK, "passive unregister returned OK");
                    {
                        uint32_t calls_after = dsync.calls;
                        ui_access_rebuild_window(w2);
                        TEST_ASSERT_EQ(dsync.calls, calls_after,
                                       "subsequent rebuild did not invoke retired provider");
                    }
                } else {
                    atomic_set(&dsync.release, 1);
                    (void)thread_join(t_rb);
                }
            }
        }
        wm_test_set_focused(w1);
    }

    (void)ui_access_unregister_text_provider(w2, g2);
    uia_test_teardown();
}

/* 6. Custom subtrees: ownership, focus guard, reparent/sibling order, churn, pool-exhaustion rollback */
static void test_uia_custom_subtrees_churn_and_rollback(void)
{
    ui_node_desc_t d;
    ui_node_id_t menu_id = 0, sub_id = 0, item_a = 0, item_b = 0, item_c = 0;
    ui_node_id_t kids[4];
    uint32_t kcount = 0;
    ui_node_t node;
    int w1, w2;
    uint32_t g1, g2;
    ui_node_id_t w1_id, w2_id, bg_item = 0;
    uint32_t i;

    uia_test_setup();
    memset(&node, 0, sizeof(node));
    memset(kids, 0, sizeof(kids));

    w1 = wm_test_create_window_ex("Main", 10, 10, 200, 150, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("Bg", 50, 50, 200, 150, WM_DEFAULT_FLAGS);
    if (w1 < 0 || w2 < 0) {
        TEST_ASSERT(0, "create windows");
        uia_test_teardown();
        return;
    }
    g1 = wm_get_window_generation(w1);
    g2 = wm_get_window_generation(w2);
    wm_test_set_focused(w1);
    ui_access_rebuild_tree();
    w1_id = ui_access_find_window_node(w1, g1);
    w2_id = ui_access_find_window_node(w2, g2);
    TEST_ASSERT(w1_id != UI_NODE_ID_NONE && w2_id != UI_NODE_ID_NONE, "both windows exist");

    /* Public upsert rejects canonical owner_kind AND mismatched window ownership */
    memset(&d, 0, sizeof(d));
    d.parent_id = UI_NODE_ID_ROOT;
    d.owner_kind = UI_OWNER_WINDOW;
    d.window_handle = w1;
    d.window_gen = g1;
    d.role = UI_ROLE_WINDOW;
    d.name = "Forged";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_ERR_INVALID,
                   "forged UI_OWNER_WINDOW rejected");

    memset(&d, 0, sizeof(d));
    d.parent_id = w1_id;
    d.owner_kind = UI_OWNER_CUSTOM;
    d.window_handle = w2;
    d.window_gen = g2;
    d.item_id = 99;
    d.item_gen = 1;
    d.role = UI_ROLE_MENU_ITEM;
    d.name = "WrongOwner";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_ERR_INVALID,
                   "mismatched custom window ownership rejected");

    /* Public remove_subtree rejects canonical window node */
    TEST_ASSERT_EQ(ui_access_remove_subtree(w1_id), UI_ACCESS_ERR_INVALID,
                   "canonical window remove_subtree rejected");

    /* Background custom upsert with UI_STATE_FOCUSED MUST NOT steal focus from w1 */
    memset(&d, 0, sizeof(d));
    d.parent_id = w2_id;
    d.owner_kind = UI_OWNER_CUSTOM;
    d.window_handle = w2;
    d.window_gen = g2;
    d.item_id = 50;
    d.item_gen = 1;
    d.role = UI_ROLE_LIST_ITEM;
    d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSED;
    d.name = "BgItem";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &bg_item), UI_ACCESS_OK, "upsert bg custom item");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w1_id, "bg custom item did not steal focus");
    if (ui_access_get_node(bg_item, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "bg item FOCUSED bit cleared");
    }
    TEST_ASSERT_EQ(ui_access_remove_subtree(bg_item), UI_ACCESS_OK, "remove bg item");

    /* Reparenting + sibling order preservation across rebuild */
    memset(&d, 0, sizeof(d));
    d.parent_id = w1_id;
    d.owner_kind = UI_OWNER_CUSTOM;
    d.window_handle = w1;
    d.window_gen = g1;
    d.item_id = 10;
    d.item_gen = 1;
    d.role = UI_ROLE_MENU_ITEM;
    d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
    d.name = "Item A";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item_a), UI_ACCESS_OK, "upsert item_a first");

    d.item_id = 20;
    d.role = UI_ROLE_MENU;
    d.name = "File Menu";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &menu_id), UI_ACCESS_OK, "upsert menu");

    d.parent_id = menu_id;
    d.item_id = 30;
    d.role = UI_ROLE_MENU;
    d.name = "Submenu";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &sub_id), UI_ACCESS_OK, "upsert submenu");

    d.parent_id = sub_id;
    d.item_id = 10;
    d.role = UI_ROLE_MENU_ITEM;
    d.name = "Item A";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item_a), UI_ACCESS_OK, "reparent item_a");

    d.item_id = 11;
    d.name = "Item B";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item_b), UI_ACCESS_OK, "upsert item_b");

    d.item_id = 12;
    d.name = "Item C";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item_c), UI_ACCESS_OK, "upsert item_c");

    d.parent_id = item_a;
    d.item_id = 20;
    d.role = UI_ROLE_MENU;
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_ERR_CYCLE, "cycle rejected");

    ui_access_rebuild_tree();
    if (ui_access_get_children_ids(sub_id, kids, 4, &kcount) == UI_ACCESS_OK && kcount == 3u) {
        TEST_ASSERT_EQ(kids[0], item_a, "sibling 0 is item_a");
        TEST_ASSERT_EQ(kids[1], item_b, "sibling 1 is item_b");
        TEST_ASSERT_EQ(kids[2], item_c, "sibling 2 is item_c");
    } else {
        TEST_ASSERT(0, "submenu children after rebuild");
    }
    TEST_ASSERT_EQ(ui_access_remove_subtree(menu_id), UI_ACCESS_OK, "remove menu subtree");

    /* ID-map churn (>4200 ephemeral custom nodes, exceeding UIA_ID_MAP_CAP=4096)
     * exercises cursor + live-hash reclamation; assert every insertion succeeds,
     * then retain a post-churn node and upsert it twice to verify no duplicate ID. */
    for (i = 0; i < 4200u; i++) {
        ui_node_id_t tmp_id = 0;
        int urc;
        memset(&d, 0, sizeof(d));
        d.parent_id = UI_NODE_ID_ROOT;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = -1;
        d.item_id = (int32_t)(1000u + i);
        d.item_gen = 1u;
        d.role = UI_ROLE_LIST_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
        d.name = "Ephemeral";
        urc = ui_access_upsert_node(&d, &tmp_id);
        TEST_ASSERT_EQ(urc, UI_ACCESS_OK, "churn upsert succeeded");
        if (urc != UI_ACCESS_OK)
            break;
        (void)ui_access_remove_subtree(tmp_id);
    }
    {
        ui_node_id_t id_first = 0, id_second = 0;
        uint32_t cnt_after_first;
        memset(&d, 0, sizeof(d));
        d.parent_id = UI_NODE_ID_ROOT;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = -1;
        d.item_id = 9001;
        d.item_gen = 1u;
        d.role = UI_ROLE_LIST_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
        d.name = "PostChurn";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &id_first), UI_ACCESS_OK, "post-churn upsert 1");
        cnt_after_first = ui_access_get_node_count();
        d.name = "PostChurnUpdated";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &id_second), UI_ACCESS_OK, "post-churn upsert 2");
        TEST_ASSERT_EQ(id_second, id_first, "post-churn repeat upsert reuses same ID (no duplicate)");
        TEST_ASSERT_EQ(ui_access_get_node_count(), cnt_after_first, "node count unchanged on repeat upsert");
        TEST_ASSERT_EQ(ui_access_remove_subtree(id_first), UI_ACCESS_OK, "cleanup post-churn node");
    }

    /* Rebuild-path ID-map reclamation (use_pins=1): create 16 controls in w1, rebuild,
     * destroy and recreate all 16 controls, rebuild again and verify surviving w1_id intact. */
    {
        int c_old[16];
        int c_new[16];
        ui_node_id_t old_ids[16];
        for (i = 0; i < 16u; i++)
            c_old[i] = ctrl_create_button(w1, 4u, 4u + i * 8u, 40u, 8u, "OldB", (ctrl_click_fn)0);
        ui_access_rebuild_tree();
        for (i = 0; i < 16u; i++) {
            old_ids[i] = (c_old[i] >= 0)
                             ? ui_access_find_control_node(w1, g1, c_old[i],
                                                           ctrl_get_generation(w1, c_old[i]))
                             : UI_NODE_ID_NONE;
        }
        ctrl_destroy_all(w1);
        for (i = 0; i < 16u; i++)
            c_new[i] = ctrl_create_button(w1, 4u, 4u + i * 8u, 40u, 8u, "NewB", (ctrl_click_fn)0);
        ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_find_window_node(w1, g1), w1_id,
                       "w1 ID survived full-map control replacement");
        if (old_ids[0] != UI_NODE_ID_NONE) {
            TEST_ASSERT_EQ(ui_access_get_node(old_ids[0], &node), UI_ACCESS_ERR_STALE_HANDLE,
                           "replaced control ID is stale");
        }
        if (c_new[0] >= 0) {
            TEST_ASSERT(ui_access_find_control_node(w1, g1, c_new[0],
                                                    ctrl_get_generation(w1, c_new[0])) != UI_NODE_ID_NONE,
                        "replacement control published");
        }
        ctrl_destroy_all(w1);
        ui_access_rebuild_tree();
    }

    /* Newly focused live control supersedes previously focused custom node in same window,
     * and moving/resizing a window translates/invalidates nested custom descendants in both
     * destination and full/target rebuild paths. */
    {
        int tb_f = ctrl_create_textbox(w1, 10, 10, 100, 24);
        int tb_bg = ctrl_create_textbox(w2, 10, 10, 100, 24);
        ui_node_id_t tb_fid, c_foc = 0, w2_menu = 0, w2_leaf = 0, post_move_item = 0;
        ui_node_t mn, ln, pm;
        TEST_ASSERT(tb_f >= 0 && tb_bg >= 0, "create textboxes for custom focus override test");
        wm_test_set_focused(w1);
        ctrl_set_focus(w1, tb_f);
        ui_access_rebuild_tree();
        tb_fid = ui_access_find_control_node(w1, g1, tb_f, ctrl_get_generation(w1, tb_f));
        TEST_ASSERT(tb_fid != UI_NODE_ID_NONE, "tb_f published");

        memset(&d, 0, sizeof(d));
        d.parent_id = w1_id;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = w1;
        d.window_gen = g1;
        d.item_id = 41001;
        d.item_gen = 1u;
        d.role = UI_ROLE_MENU_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE | UI_STATE_FOCUSED;
        d.name = "FocusedCustom";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &c_foc), UI_ACCESS_OK, "upsert focused custom");
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), c_foc, "custom item initially focused");

        /* Background window control focus MUST NOT invalidate active window's custom focus
         * AND must NOT advance WM's input focus revision (preserving active queued keys). */
        {
            int32_t fw_bg = -1;
            uint32_t fg_bg = 0u, rev_bg0 = 0u, rev_bg1 = 0u;
            wm_snapshot_focused_target(&fw_bg, &fg_bg, &rev_bg0);
            ctrl_set_focus(w2, tb_bg);
            wm_snapshot_focused_target(&fw_bg, &fg_bg, &rev_bg1);
            TEST_ASSERT_EQ(rev_bg1, rev_bg0,
                           "background ctrl_set_focus preserved active WM input focus_rev");
        }
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), c_foc,
                       "background window ctrl_set_focus preserved active custom focus");

        /* Control slot reuse across windows MUST NOT leak focus_claim_rev to another window:
         * destroy w1's controls (freeing its slot), focus custom node in w2 (no controls),
         * then create an unfocused control in w2 reusing w1's slot -> w2 custom focus persists. */
        ctrl_destroy_all(w1);
        ctrl_destroy_all(w2);
        wm_test_set_focused(w2);
        ui_access_rebuild_tree();
        {
            ui_node_id_t w2_cfoc = 0;
            int w2_btn;
            memset(&d, 0, sizeof(d));
            d.parent_id = w2_id;
            d.owner_kind = UI_OWNER_CUSTOM;
            d.window_handle = w2;
            d.window_gen = g2;
            d.item_id = 41009;
            d.item_gen = 1u;
            d.role = UI_ROLE_MENU_ITEM;
            d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE | UI_STATE_FOCUSED;
            d.name = "W2CustomFocus";
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, &w2_cfoc), UI_ACCESS_OK,
                           "upsert focused custom in w2 before control slot reuse");
            w2_btn = ctrl_create_button(w2, 10, 10, 60, 22, "Unfocused", (ctrl_click_fn)0);
            TEST_ASSERT(w2_btn >= 0, "create unfocused control reusing freed slot");
            ui_access_rebuild_window(w2);
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_cfoc,
                           "slot reuse with unfocused control preserved w2 custom focus");
            TEST_ASSERT_EQ(ui_access_remove_subtree(w2_cfoc), UI_ACCESS_OK, "clean w2 custom focus");
            ctrl_destroy_all(w2);
        }
        wm_test_set_focused(w1);
        tb_f = ctrl_create_textbox(w1, 10, 10, 100, 24);
        ctrl_set_focus(w1, tb_f);
        ui_access_rebuild_tree();
        tb_fid = ui_access_find_control_node(w1, g1, tb_f, ctrl_get_generation(w1, tb_f));
        memset(&d, 0, sizeof(d));
        d.parent_id = w1_id;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = w1;
        d.window_gen = g1;
        d.item_id = 41001;
        d.item_gen = 1u;
        d.role = UI_ROLE_MENU_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE | UI_STATE_FOCUSED;
        d.name = "FocusedCustom";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &c_foc), UI_ACCESS_OK, "re-upsert focused custom");

        /* Same-window explicit ctrl_set_focus (even when tb_f was already focused_id)
         * supersedes custom focus in BOTH partial and full rebuilds */
        ctrl_set_focus(w1, tb_f);
        ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb_fid,
                       "partial rebuild gave focus to newly focused textbox over stale custom");
        TEST_ASSERT_EQ(ui_access_get_node(c_foc, &node), UI_ACCESS_OK, "get stale custom");
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "stale custom lost FOCUSED bit");
        ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb_fid,
                       "full rebuild kept focus on textbox over stale custom");
        TEST_ASSERT_EQ(ui_access_remove_subtree(c_foc), UI_ACCESS_OK, "clean custom focus node");
        ctrl_destroy(w1, tb_f);
        ctrl_destroy(w2, tb_bg);

        /* Nested custom descendants under w2: translate on move (dest + full),
         * post-move upsert NOT double-translated, minimize/restore effective visibility,
         * and resize invalidation */
        memset(&d, 0, sizeof(d));
        d.parent_id = w2_id;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = w2;
        d.window_gen = g2;
        d.item_id = 41010;
        d.item_gen = 1u;
        d.role = UI_ROLE_MENU;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
        d.x = 100; d.y = 120; d.w = 80; d.h = 60;
        d.name = "W2Menu";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &w2_menu), UI_ACCESS_OK, "upsert w2 menu");
        d.parent_id = w2_menu;
        d.item_id = 41011;
        d.role = UI_ROLE_MENU_ITEM;
        d.x = 105; d.y = 140; d.w = 70; d.h = 20;
        d.name = "W2MenuItem";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &w2_leaf), UI_ACCESS_OK, "upsert nested w2 item");

        /* Immediate parent->descendant effective state propagation on upsert (no rebuild):
         * hiding or marking parent unavailable immediately updates child AND grandchild,
         * and restoring parent immediately restores them. */
        {
            ui_node_id_t w2_grand = 0;
            ui_node_t gn;
            d.parent_id = w2_leaf;
            d.item_id = 41013;
            d.role = UI_ROLE_LIST_ITEM;
            d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
            d.x = 108; d.y = 144; d.w = 50; d.h = 16;
            d.name = "W2Grandchild";
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, &w2_grand), UI_ACCESS_OK, "upsert grandchild");

            /* Hide w2_menu via upsert -> leaf and grandchild IMMEDIATELY become OFFSCREEN */
            d.parent_id = w2_id;
            d.item_id = 41010;
            d.role = UI_ROLE_MENU;
            d.states = UI_STATE_ENABLED; /* hidden */
            d.x = 100; d.y = 120; d.w = 80; d.h = 60;
            d.name = "W2Menu";
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_OK, "hide w2_menu");
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get hidden leaf");
            TEST_ASSERT_EQ(ui_access_get_node(w2_grand, &gn), UI_ACCESS_OK, "get hidden grandchild");
            TEST_ASSERT((ln.states & UI_STATE_OFFSCREEN) != 0u && (ln.states & UI_STATE_VISIBLE) == 0u,
                        "hiding parent immediately hid child");
            TEST_ASSERT((gn.states & UI_STATE_OFFSCREEN) != 0u && (gn.states & UI_STATE_VISIBLE) == 0u,
                        "hiding parent immediately hid grandchild");

            /* Mark w2_menu UNAVAILABLE -> child and grandchild IMMEDIATELY become UNAVAILABLE */
            d.states = UI_STATE_ENABLED | UI_STATE_UNAVAILABLE;
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_OK, "unavail w2_menu");
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get unavail leaf");
            TEST_ASSERT_EQ(ui_access_get_node(w2_grand, &gn), UI_ACCESS_OK, "get unavail grandchild");
            TEST_ASSERT((ln.states & UI_STATE_UNAVAILABLE) != 0u, "unavail parent marked child unavail");
            TEST_ASSERT((gn.states & UI_STATE_UNAVAILABLE) != 0u, "unavail parent marked grandchild unavail");

            /* Restore w2_menu VISIBLE -> child and grandchild IMMEDIATELY recover VISIBLE */
            d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_OK, "restore w2_menu");
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get restored leaf");
            TEST_ASSERT_EQ(ui_access_get_node(w2_grand, &gn), UI_ACCESS_OK, "get restored grandchild");
            TEST_ASSERT((ln.states & UI_STATE_VISIBLE) != 0u && (ln.states & UI_STATE_UNAVAILABLE) == 0u,
                        "restoring parent immediately restored child");
            TEST_ASSERT((gn.states & UI_STATE_VISIBLE) != 0u && (gn.states & UI_STATE_UNAVAILABLE) == 0u,
                        "restoring parent immediately restored grandchild");
            TEST_ASSERT_EQ(ui_access_remove_subtree(w2_grand), UI_ACCESS_OK, "clean grandchild");
        }

        /* Destination move path: move w2 (+25, +35), upsert fresh item AFTER move before rebuild */
        wm_move_window(w2, 75, 85);
        d.parent_id = w2_id;
        d.item_id = 41012;
        d.role = UI_ROLE_LIST_ITEM;
        d.x = 200; d.y = 210; d.w = 60; d.h = 20;
        d.name = "PostMoveItem";
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &post_move_item), UI_ACCESS_OK,
                       "upsert custom item after wm_move_window before rebuild");
        wm_test_set_focused(w2);
        ui_access_rebuild_window(w1);
        memset(&mn, 0, sizeof(mn));
        memset(&ln, 0, sizeof(ln));
        memset(&pm, 0, sizeof(pm));
        TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get dest moved menu");
        TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get dest moved leaf");
        TEST_ASSERT_EQ(ui_access_get_node(post_move_item, &pm), UI_ACCESS_OK, "get post-move item");
        TEST_ASSERT_EQ(mn.x, 125, "dest moved menu x");
        TEST_ASSERT_EQ(mn.y, 155, "dest moved menu y");
        TEST_ASSERT_EQ(ln.x, 130, "dest moved nested leaf x");
        TEST_ASSERT_EQ(ln.y, 175, "dest moved nested leaf y");
        TEST_ASSERT_EQ(pm.x, 200, "post-move custom item x not double-translated");
        TEST_ASSERT_EQ(pm.y, 210, "post-move custom item y not double-translated");

        /* Minimize w2 -> nested custom descendants become OFFSCREEN (!VISIBLE); restore -> VISIBLE */
        wm_minimize(w2);
        ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get minimized menu");
        TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get minimized leaf");
        TEST_ASSERT((mn.states & UI_STATE_OFFSCREEN) != 0u &&
                    (mn.states & UI_STATE_VISIBLE) == 0u, "minimized menu is offscreen");
        TEST_ASSERT((ln.states & UI_STATE_OFFSCREEN) != 0u &&
                    (ln.states & UI_STATE_VISIBLE) == 0u, "minimized nested leaf is offscreen");
        wm_restore(w2);
        ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get restored menu");
        TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get restored leaf");
        TEST_ASSERT((mn.states & UI_STATE_VISIBLE) != 0u &&
                    (mn.states & UI_STATE_OFFSCREEN) == 0u, "restored menu recovered visible");
        TEST_ASSERT((ln.states & UI_STATE_VISIBLE) != 0u &&
                    (ln.states & UI_STATE_OFFSCREEN) == 0u, "restored nested leaf recovered visible");

        /* Full rebuild move path: move w2 (+10, +20), full rebuild */
        wm_move_window(w2, 85, 105);
        ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get full moved menu");
        TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get full moved leaf");
        TEST_ASSERT_EQ(mn.x, 135, "full moved menu x");
        TEST_ASSERT_EQ(mn.y, 175, "full moved menu y");
        TEST_ASSERT_EQ(ln.x, 140, "full moved nested leaf x");
        TEST_ASSERT_EQ(ln.y, 195, "full moved nested leaf y");

        /* Resize path: resize w2, target rebuild invalidates nested custom geometry;
         * republishing ONLY the parent menu must NOT make the stale child visible again. */
        wm_resize_window(w2, 260u, 190u);
        ui_access_rebuild_window(w2);
        TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get resized menu");
        TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get resized leaf");
        TEST_ASSERT((mn.states & UI_STATE_UNAVAILABLE) != 0u &&
                    (mn.states & UI_STATE_OFFSCREEN) != 0u, "resized menu invalidated");
        TEST_ASSERT((ln.states & UI_STATE_UNAVAILABLE) != 0u &&
                    (ln.states & UI_STATE_OFFSCREEN) != 0u, "resized nested leaf invalidated");
        {
            ui_node_desc_t mp;
            memset(&mp, 0, sizeof(mp));
            mp.parent_id = w2_id;
            mp.owner_kind = UI_OWNER_CUSTOM;
            mp.window_handle = w2;
            mp.window_gen = g2;
            mp.item_id = 41010;
            mp.item_gen = 1u;
            mp.role = UI_ROLE_MENU;
            mp.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
            mp.x = 135; mp.y = 175; mp.w = 90; mp.h = 65;
            mp.name = "W2Menu";
            TEST_ASSERT_EQ(ui_access_upsert_node(&mp, (ui_node_id_t *)0), UI_ACCESS_OK,
                           "republish resized parent menu only");
            TEST_ASSERT_EQ(ui_access_get_node(w2_menu, &mn), UI_ACCESS_OK, "get republished menu");
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK, "get stale child after parent republish");
            TEST_ASSERT((mn.states & UI_STATE_VISIBLE) != 0u &&
                        (mn.states & UI_STATE_UNAVAILABLE) == 0u, "republished parent menu is visible");
            TEST_ASSERT((ln.states & UI_STATE_UNAVAILABLE) != 0u &&
                        (ln.states & UI_STATE_OFFSCREEN) != 0u &&
                        (ln.states & UI_STATE_VISIBLE) == 0u,
                        "stale child remained unavailable after parent-only republish");

            /* Resize active w2, republish focused child THEN parent BEFORE rebuild:
             * fresh child must stay available and focused both immediately and after rebuild. */
            wm_focus_window(w2);
            wm_resize_window(w2, 300u, 220u);
            {
                ui_node_desc_t lp;
                memset(&lp, 0, sizeof(lp));
                lp.parent_id = w2_menu;
                lp.owner_kind = UI_OWNER_CUSTOM;
                lp.window_handle = w2;
                lp.window_gen = g2;
                lp.item_id = 41011;
                lp.item_gen = 1u;
                lp.role = UI_ROLE_MENU_ITEM;
                lp.states = UI_STATE_VISIBLE | UI_STATE_ENABLED |
                            UI_STATE_FOCUSABLE | UI_STATE_FOCUSED;
                lp.x = 140; lp.y = 195; lp.w = 80; lp.h = 22;
                lp.name = "W2Leaf";
                TEST_ASSERT_EQ(ui_access_upsert_node(&lp, (ui_node_id_t *)0), UI_ACCESS_OK,
                               "republish focused child after resize before rebuild");
            }
            mp.w = 100; mp.h = 72;
            TEST_ASSERT_EQ(ui_access_upsert_node(&mp, (ui_node_id_t *)0), UI_ACCESS_OK,
                           "republish parent after focused child before rebuild");
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK,
                           "get fresh focused child immediately after parent republish");
            TEST_ASSERT((ln.states & UI_STATE_VISIBLE) != 0u &&
                        (ln.states & UI_STATE_FOCUSED) != 0u &&
                        (ln.states & UI_STATE_UNAVAILABLE) == 0u &&
                        (ln.states & UI_STATE_OFFSCREEN) == 0u,
                        "fresh child stayed visible and focused immediately before rebuild");
            ui_access_rebuild_window(w2);
            TEST_ASSERT_EQ(ui_access_get_node(w2_leaf, &ln), UI_ACCESS_OK,
                           "get fresh focused child after window rebuild");
            TEST_ASSERT((ln.states & UI_STATE_VISIBLE) != 0u &&
                        (ln.states & UI_STATE_FOCUSED) != 0u &&
                        (ln.states & UI_STATE_UNAVAILABLE) == 0u &&
                        (ln.states & UI_STATE_OFFSCREEN) == 0u,
                        "fresh child stayed visible and focused after rebuild");
        }

        TEST_ASSERT_EQ(ui_access_remove_subtree(w2_menu), UI_ACCESS_OK, "clean w2 custom subtree");
        TEST_ASSERT_EQ(ui_access_remove_subtree(post_move_item), UI_ACCESS_OK, "clean post-move item");

        /* A -> B (remove_subtree) -> A (unfocused custom insert) must reconcile active focus back to A */
        {
            ui_node_id_t tmp_rm = 0, tmp_ins = 0;
            wm_test_set_focused(w1);
            ui_access_rebuild_tree();
            memset(&d, 0, sizeof(d));
            d.parent_id = UI_NODE_ID_ROOT;
            d.owner_kind = UI_OWNER_CUSTOM;
            d.window_handle = -1;
            d.item_id = 41090;
            d.item_gen = 1u;
            d.role = UI_ROLE_LIST_ITEM;
            d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
            d.name = "TmpRemove";
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, &tmp_rm), UI_ACCESS_OK, "upsert tmp_rm");
            wm_test_set_focused(w2);
            TEST_ASSERT_EQ(ui_access_remove_subtree(tmp_rm), UI_ACCESS_OK, "remove while w2 focused");
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_id, "remove reconciled focus to w2");
            wm_test_set_focused(w1);
            d.item_id = 41091;
            d.name = "TmpInsert";
            TEST_ASSERT_EQ(ui_access_upsert_node(&d, &tmp_ins), UI_ACCESS_OK, "unfocused insert after back to w1");
            TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w1_id,
                           "unfocused insert after B-removal reconciled active focus back to w1");
            TEST_ASSERT_EQ(ui_access_remove_subtree(tmp_ins), UI_ACCESS_OK, "clean tmp_ins");
        }
        wm_test_set_focused(w1);
        ui_access_rebuild_tree();
    }

    /* Custom nodes have their own limit, so a full set of them never keeps a window off the
     * tree: a window that takes focus is published and focused by the very next refresh,
     * before any custom node is released. */
    {
        ui_node_id_t first_filler = 0;
        ui_node_id_t extra_id, refused = 0;
        uint32_t filled = 0u;
        uint32_t rev_before, cnt_before;
        int w_extra, w_more;

        memset(&d, 0, sizeof(d));
        d.parent_id = UI_NODE_ID_ROOT;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = -1;
        d.item_gen = 1u;
        d.role = UI_ROLE_LIST_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
        d.name = "Filler";
        for (i = 0; i <= UI_ACCESS_MAX_CUSTOM_NODES; i++) {
            ui_node_id_t fid = 0;
            d.item_id = (int32_t)(50000u + i);
            if (ui_access_upsert_node(&d, &fid) != UI_ACCESS_OK)
                break;
            if (first_filler == 0)
                first_filler = fid;
            filled++;
        }
        TEST_ASSERT(filled > 0u && filled <= UI_ACCESS_MAX_CUSTOM_NODES, "custom limit reached");
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &refused), UI_ACCESS_ERR_NO_SPACE,
                       "custom node past the limit refused");
        TEST_ASSERT(ui_access_get_node_count() < UI_ACCESS_MAX_NODES,
                    "custom limit leaves room for windows");

        /* Partial refresh of another window publishes the newly focused one */
        rev_before = ui_access_get_tree_revision();
        cnt_before = ui_access_get_node_count();
        w_extra = wm_test_create_window_ex("Overflow", 80, 80, 120, 90, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_extra >= 0, "create window with custom nodes at the limit");
        (void)ui_access_rebuild_window(w1);
        extra_id = ui_access_find_window_node(w_extra, wm_get_window_generation(w_extra));
        TEST_ASSERT(extra_id != UI_NODE_ID_NONE, "focused window published at the custom limit");
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), extra_id,
                       "semantic focus followed the WM at the custom limit");
        TEST_ASSERT_EQ(ui_access_get_node_count(), cnt_before + 1u, "one window node added");
        TEST_ASSERT(ui_access_get_tree_revision() > rev_before, "refresh advanced rev");

        /* So does a full rebuild, and nothing already published changes identity */
        w_more = wm_test_create_window_ex("Overflow 2", 90, 90, 120, 90, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_more >= 0, "create second window at the limit");
        TEST_ASSERT_EQ(ui_access_rebuild_tree(), cnt_before + 2u, "full rebuild kept every node");
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(),
                       ui_access_find_window_node(w_more, wm_get_window_generation(w_more)),
                       "full rebuild focused the second window");
        TEST_ASSERT_EQ(ui_access_find_window_node(w1, g1), w1_id, "w1 ID preserved at the limit");
        TEST_ASSERT_EQ(ui_access_find_window_node(w2, g2), w2_id, "w2 ID preserved at the limit");
        TEST_ASSERT_EQ(ui_access_get_node(first_filler, &node), UI_ACCESS_OK, "custom node kept its ID");

        /* Refreshing one window reuses its slots: the span a refresh copies stays what the
         * tree holds, however many refreshes run. */
        TEST_ASSERT_EQ(ui_access_test_slot_span(), ui_access_get_node_count(), "full rebuild packs slots");
        for (i = 0; i < 200u; i++)
            (void)ui_access_rebuild_window(w1);
        TEST_ASSERT_EQ(ui_access_test_slot_span(), ui_access_get_node_count(),
                       "200 window refreshes kept slots packed");

        /* Releasing one custom node admits one more */
        TEST_ASSERT_EQ(ui_access_remove_subtree(first_filler), UI_ACCESS_OK, "free one filler");
        TEST_ASSERT_EQ(ui_access_upsert_node(&d, &refused), UI_ACCESS_OK, "freed custom slot reusable");
    }

    uia_test_teardown();
}

static void test_uia_window_metadata_and_atomic_focus_rev(void)
{
    int w1, w2;
    uint32_t g1, g2;
    ui_node_id_t w1_id, w2_id;
    ui_node_t n1, n2;
    wm_window_snapshot_t snap;
    int32_t foc_wh = -1;
    uint32_t foc_gen = 0u, rev_before = 0u, rev_after = 0u;

    uia_test_setup();

    w1 = wm_test_create_window_ex("Settings Panel", 40, 50, 320, 200, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("", 120, 90, 240, 160, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w1 >= 0 && w2 >= 0, "create titled and untitled windows");
    g1 = wm_get_window_generation(w1);
    g2 = wm_get_window_generation(w2);

    TEST_ASSERT_EQ(wm_set_window_accessible_metadata(w1, "System configuration window",
                                                     "app.settings.main"),
                   0, "set window accessible metadata");

    /* Coherent WM snapshot verifies title, metadata, and generation guard */
    memset(&snap, 0, sizeof(snap));
    TEST_ASSERT_EQ(wm_snapshot_window(w1, g1, &snap), 0, "snapshot w1 succeeds");
    TEST_ASSERT_EQ(strcmp(snap.title, "Settings Panel"), 0, "snapshot title matches");
    TEST_ASSERT_EQ(strcmp(snap.accessible_desc, "System configuration window"), 0,
                   "snapshot accessible_desc matches");
    TEST_ASSERT_EQ(strcmp(snap.inventory_id, "app.settings.main"), 0,
                   "snapshot inventory_id matches");
    TEST_ASSERT_EQ(wm_snapshot_window(w1, g1 + 1u, &snap), -1,
                   "snapshot rejects mismatched generation");

    /* Full rebuild publishes caption, description, inventory_id; empty title uses fallback */
    TEST_ASSERT(ui_access_rebuild_tree() >= 3u, "full rebuild publishes windows");
    w1_id = ui_access_find_window_node(w1, g1);
    w2_id = ui_access_find_window_node(w2, g2);
    TEST_ASSERT(w1_id != UI_NODE_ID_NONE && w2_id != UI_NODE_ID_NONE, "find window nodes");
    TEST_ASSERT_EQ(ui_access_get_node(w1_id, &n1), UI_ACCESS_OK, "get w1 node");
    TEST_ASSERT_EQ(ui_access_get_node(w2_id, &n2), UI_ACCESS_OK, "get w2 node");
    TEST_ASSERT_EQ(strcmp(n1.name, "Settings Panel"), 0, "w1 node uses displayed caption");
    TEST_ASSERT_EQ(strcmp(n1.description, "System configuration window"), 0,
                   "w1 node preserves description");
    TEST_ASSERT_EQ(strcmp(n1.inventory_id, "app.settings.main"), 0,
                   "w1 node preserves inventory_id");
    TEST_ASSERT(n2.name[0] == 'W' && n2.name[1] == 'i', "untitled window uses fallback name");

    /* Partial rebuild preserves updated caption/metadata */
    TEST_ASSERT_EQ(wm_set_window_accessible_metadata(w1, "Updated settings view",
                                                     "app.settings.v2"),
                   0, "update w1 accessible metadata");
    (void)ui_access_rebuild_window(w1);
    TEST_ASSERT_EQ(ui_access_get_node(w1_id, &n1), UI_ACCESS_OK, "get w1 node after partial");
    TEST_ASSERT_EQ(strcmp(n1.name, "Settings Panel"), 0, "w1 caption preserved after partial");
    TEST_ASSERT_EQ(strcmp(n1.description, "Updated settings view"), 0,
                   "w1 description updated on partial rebuild");
    TEST_ASSERT_EQ(strcmp(n1.inventory_id, "app.settings.v2"), 0,
                   "w1 inventory_id updated on partial rebuild");

    /* Atomic wm_bump_input_focus_if_active: focus switch from w1 to w2 means
     * a delayed bump for w1 or stale gen never invalidates w2's input_focus_rev. */
    wm_focus_window(w2);
    wm_snapshot_focused_target(&foc_wh, &foc_gen, &rev_before);
    TEST_ASSERT_EQ(foc_wh, w2, "w2 is focused");
    TEST_ASSERT_EQ(wm_bump_input_focus_if_active(w1, g1), 0,
                   "inactive w1 cannot bump active w2 input_focus_rev");
    TEST_ASSERT_EQ(wm_bump_input_focus_if_active(w2, g2 + 1u), 0,
                   "stale w2 gen cannot bump input_focus_rev");
    wm_snapshot_focused_target(&foc_wh, &foc_gen, &rev_after);
    TEST_ASSERT_EQ(rev_after, rev_before, "w2 input_focus_rev preserved");
    TEST_ASSERT_EQ(wm_bump_input_focus_if_active(w2, g2), 1,
                   "active w2 with matching gen bumps input_focus_rev");
    wm_snapshot_focused_target(&foc_wh, &foc_gen, &rev_after);
    TEST_ASSERT_EQ(rev_after, rev_before + 1u, "w2 input_focus_rev advanced by 1");

    uia_test_teardown();
}

static int s_term_test_wh = -1;

static int uia_test_create_term_window(void)
{
    s_term_test_wh = wm_test_create_window_ex("Command Prompt", 50, 30,
                                              640u, 384u,
                                              WM_DEFAULT_FLAGS);
    return s_term_test_wh;
}

typedef struct {
    int bg_win;
    int fired;
} uia_busy_close_ctx_t;

static int uia_busy_close_provider(int32_t window_handle, uint32_t window_gen,
                                   ui_text_surface_snapshot_t *out, void *ctx)
{
    uia_busy_close_ctx_t *bc = (uia_busy_close_ctx_t *)ctx;
    (void)window_handle;
    (void)window_gen;
    if (bc && !bc->fired && bc->bg_win >= 0) {
        bc->fired = 1;
        /* Destroy an unrelated background window WHILE s_uia_rebuild_busy is held:
         * wm_destroy_window() hits the busy rebuild and sets s_uia_full_dirty,
         * which the owning rebuild must drain before returning. */
        wm_destroy_window(bc->bg_win);
    }
    memset(out, 0, sizeof(*out));
    out->x = 10; out->y = 10; out->w = 100; out->h = 40;
    out->rows = 1u; out->cols = 10u;
    out->text[0] = 'O'; out->text[1] = 'K'; out->text[2] = '\0';
    return 0;
}

static int uia_noop_snap_provider(int32_t window_handle, uint32_t window_gen,
                                  ui_text_surface_snapshot_t *out, void *ctx)
{
    (void)window_handle;
    (void)window_gen;
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->x = 10; out->y = 10; out->w = 100; out->h = 40;
    out->rows = 1u; out->cols = 10u;
    out->text[0] = 'O'; out->text[1] = 'K'; out->text[2] = '\0';
    return 0;
}

typedef struct {
    ui_node_id_t node_id;
    atomic_t     entered;
    atomic_t     release;
    atomic_t     done;
} uia_range_gate_t;

static int uia_gate_range_cb(int32_t window_handle, uint32_t window_gen,
                             uint32_t start_row, uint32_t row_count,
                             char *out_buf, uint32_t out_cap,
                             uint32_t *out_len, uint32_t *out_caret_row,
                             uint32_t *out_caret_col, uint32_t *out_total_rows,
                             void *ctx)
{
    uia_range_gate_t *g = (uia_range_gate_t *)ctx;
    uint32_t spins;
    (void)window_handle;
    (void)window_gen;
    (void)start_row;
    (void)row_count;
    if (g) {
        atomic_set(&g->entered, 1);
        for (spins = 0u; spins < 50000u && atomic_read(&g->release) == 0; spins++)
            yield();
    }
    if (out_buf && out_cap > 2u) {
        out_buf[0] = 'G'; out_buf[1] = 'T'; out_buf[2] = '\0';
    }
    if (out_len) *out_len = 2u;
    if (out_caret_row) *out_caret_row = 0u;
    if (out_caret_col) *out_caret_col = 2u;
    if (out_total_rows) *out_total_rows = 1u;
    return 0;
}

static void uia_range_gate_worker(void *arg)
{
    uia_range_gate_t *g = (uia_range_gate_t *)arg;
    char buf[16];
    uint32_t len = 0u, cr = 0u, cc = 0u, tr = 0u;
    (void)ui_access_read_text_range(g->node_id, 0u, 1u, buf, sizeof(buf),
                                    &len, &cr, &cc, &tr);
    atomic_set(&g->done, 1);
}

typedef struct {
    int32_t  target_wh;
    uint32_t target_gen;
    int      do_async;
    int      sync_rc;
    int      async_rc;
} uia_cross_unreg_ctx_t;

static int uia_cross_unreg_range_cb(int32_t window_handle, uint32_t window_gen,
                                    uint32_t start_row, uint32_t row_count,
                                    char *out_buf, uint32_t out_cap,
                                    uint32_t *out_len, uint32_t *out_caret_row,
                                    uint32_t *out_caret_col, uint32_t *out_total_rows,
                                    void *ctx)
{
    uia_cross_unreg_ctx_t *cu = (uia_cross_unreg_ctx_t *)ctx;
    (void)window_handle;
    (void)window_gen;
    (void)start_row;
    (void)row_count;
    if (cu) {
        /* Synchronous cross-provider teardown must be rejected before mutating target
         * (both when target is idle and when target is in-flight). */
        cu->sync_rc = ui_access_unregister_text_provider(cu->target_wh, cu->target_gen);
        if (cu->do_async) {
            /* Explicit non-blocking async retirement must succeed and defer removal. */
            cu->async_rc = ui_access_retire_text_provider_async(cu->target_wh, cu->target_gen);
        }
    }
    if (out_buf && out_cap > 2u) {
        out_buf[0] = 'X'; out_buf[1] = 'U'; out_buf[2] = '\0';
    }
    if (out_len) *out_len = 2u;
    if (out_caret_row) *out_caret_row = 0u;
    if (out_caret_col) *out_caret_col = 2u;
    if (out_total_rows) *out_total_rows = 1u;
    return 0;
}

static uia_range_gate_t s_test_gate_b;
static uia_range_gate_t s_test_gate1;
static uia_range_gate_t s_test_gate2;
static uia_drain_sync_t s_test_wsync;

typedef struct {
    ui_node_id_t inner_node;
    int          inner_rc;
} uia_nested_outer_ctx_t;

static int uia_nested_outer_range_cb(int32_t window_handle, uint32_t window_gen,
                                     uint32_t start_row, uint32_t row_count,
                                     char *out_buf, uint32_t out_cap,
                                     uint32_t *out_len, uint32_t *out_caret_row,
                                     uint32_t *out_caret_col, uint32_t *out_total_rows,
                                     void *ctx)
{
    uia_nested_outer_ctx_t *nc = (uia_nested_outer_ctx_t *)ctx;
    char ibuf[16];
    uint32_t ilen = 0u, icr = 0u, icc = 0u, itr = 0u;
    (void)window_handle;
    (void)window_gen;
    (void)start_row;
    (void)row_count;
    if (nc) {
        nc->inner_rc = ui_access_read_text_range(nc->inner_node, 0u, 1u, ibuf, sizeof(ibuf),
                                                 &ilen, &icr, &icc, &itr);
    }
    if (out_buf && out_cap > 2u) {
        out_buf[0] = 'O'; out_buf[1] = 'U'; out_buf[2] = '\0';
    }
    if (out_len) *out_len = 2u;
    if (out_caret_row) *out_caret_row = 0u;
    if (out_caret_col) *out_caret_col = 2u;
    if (out_total_rows) *out_total_rows = 1u;
    return 0;
}

static int uia_fallback_offset_snap_provider(int32_t window_handle, uint32_t window_gen,
                                             ui_text_surface_snapshot_t *out, void *ctx)
{
    (void)window_handle;
    (void)window_gen;
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->x = 10; out->y = 10; out->w = 120; out->h = 60;
    out->rows = 4u;
    out->cols = 10u;
    out->caret_row = 3u;
    out->caret_col = 2u;
    out->row_offset = 2u;
    memcpy(out->text, "L2\nL3", 6u);
    return 0;
}

static int uia_self_retire_range_cb(int32_t window_handle, uint32_t window_gen,
                                    uint32_t start_row, uint32_t row_count,
                                    char *out_buf, uint32_t out_cap,
                                    uint32_t *out_len, uint32_t *out_caret_row,
                                    uint32_t *out_caret_col, uint32_t *out_total_rows,
                                    void *ctx)
{
    int *mode = (int *)ctx;
    (void)start_row;
    (void)row_count;
    if (mode && *mode == 1) {
        /* Self-unregister from inside range callback must defer without deadlocking. */
        (void)ui_access_unregister_text_provider(window_handle, window_gen);
    } else if (mode && *mode == 2) {
        /* Self-replace from inside range callback must defer without deadlocking. */
        (void)ui_access_register_text_provider(window_handle, window_gen,
                                               uia_noop_snap_provider, UIA_NO_RANGE, (void *)0);
    }
    if (out_buf && out_cap > 2u) {
        out_buf[0] = 'R'; out_buf[1] = 'G'; out_buf[2] = '\0';
    }
    if (out_len) *out_len = 2u;
    if (out_caret_row) *out_caret_row = 0u;
    if (out_caret_col) *out_caret_col = 2u;
    if (out_total_rows) *out_total_rows = 1u;
    return 0;
}

static void test_uia_production_terminal_and_dirty_sync(void)
{
    uint32_t tgen;
    ui_node_id_t ts_id;
    ui_node_t ts_node;
    int w_ctl, tb;
    uint32_t g_ctl;
    ui_node_id_t tb_id;
    ui_node_t tb_node;
    int w_fg, w_bg;
    uint32_t g_fg, g_bg;
    ui_node_id_t bg_id;
    uia_busy_close_ctx_t bc;

    uia_test_setup();
    s_term_test_wh = -1;
    terminal_test_set_window_creator(uia_test_create_term_window);

    /* 1. Production terminal_open() registers term_ui_text_provider + metadata and
     * publishes screen-space client coordinates (not screen origin 0,0). */
    TEST_ASSERT_EQ(terminal_open(), 0, "production terminal_open succeeds");
    TEST_ASSERT(s_term_test_wh >= 0, "terminal window created");
    tgen = wm_get_window_generation(s_term_test_wh);
    ts_id = ui_access_find_text_surface_node(s_term_test_wh, tgen);
    TEST_ASSERT(ts_id != UI_NODE_ID_NONE, "terminal text surface node published on open");
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_OK, "get terminal text surface");
    TEST_ASSERT_EQ(ts_node.x, 50 + (int32_t)WM_BORDER_WIDTH, "terminal surface screen x");
    TEST_ASSERT_EQ(ts_node.y, 30 + (int32_t)WM_TITLEBAR_HEIGHT, "terminal surface screen y");
    TEST_ASSERT_EQ(strcmp(ts_node.name, "Command Prompt Terminal"), 0, "terminal surface name");
    TEST_ASSERT((ts_node.states & UI_STATE_READONLY) != 0u, "terminal output is read-only");
    TEST_ASSERT((ts_node.actions & UI_ACTION_SET_VALUE) == 0u, "terminal offers no value to set");

    /* 2. Terminal output + move mark UIA dirty; flush_dirty_quiet updates without explicit rebuild. */
    terminal_putchar('H');
    terminal_putchar('i');
    wm_move_window(s_term_test_wh, 90, 75);
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_OK, "get updated terminal node");
    TEST_ASSERT_EQ(ts_node.x, 90 + (int32_t)WM_BORDER_WIDTH, "moved terminal surface screen x");
    TEST_ASSERT_EQ(ts_node.y, 75 + (int32_t)WM_TITLEBAR_HEIGHT, "moved terminal surface screen y");
    TEST_ASSERT_EQ(strcmp(ts_node.value.text, "Hi"), 0, "terminal output reflected via dirty flush");
    TEST_ASSERT_EQ(ts_node.value.caret_col, 2u, "terminal caret col matches output");

    /* 3. Populate wide line BEFORE shrinking to 96px (10 cols: 2*8px pad + 10*8px),
     * verify exact horizontal viewport slice (hidden prefix omitted) and caret_col == 9. */
    terminal_putchar('\n');
    {
        const char *wide = "0123456789ABCDEFGHIJ";
        int i;
        for (i = 0; wide[i]; i++)
            terminal_putchar(wide[i]);
    }
    wm_resize_window(s_term_test_wh, 96u, 80u);
    terminal_on_window_resized(s_term_test_wh, tgen, 96u, 80u);
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_OK, "get narrowed terminal node");
    TEST_ASSERT_EQ(ts_node.value.caret_col, 9u, "narrowed caret clamped to cols-1");
    TEST_ASSERT(strstr(ts_node.value.text, "ABCDEFGHIJ") != (const char *)0,
                "narrowed viewport exposes visible rightmost slice");
    TEST_ASSERT(strstr(ts_node.value.text, "0123456789") == (const char *)0,
                "narrowed viewport omits hidden left columns");

    /* 3a. Exact-width pending-wrap case at 96px (10 cols): writing 10 chars stops
     * at caret_col == 9 (cols - 1) without losing column 0. */
    terminal_putchar('\n');
    {
        const char *exact10 = "PQRS123456";
        int i;
        for (i = 0; exact10[i]; i++)
            terminal_putchar(exact10[i]);
    }
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_OK, "get exact-width terminal node");
    TEST_ASSERT_EQ(ts_node.inventory_id[0], '\0', "terminal claims no inventory record");
    TEST_ASSERT_EQ(ts_node.value.caret_col, 9u, "exact-width pending wrap clamps caret_col to cols-1");
    TEST_ASSERT(strstr(ts_node.value.text, "PQRS123456") != (const char *)0,
                "exact-width pending wrap keeps all 10 columns visible");

    /* 3b. Exceed 255 visible bytes across multiple rows: range API retrieves BOTH
     * earliest visible row (row 0) AND latest prompt + exact caret without truncation. */
    wm_resize_window(s_term_test_wh, 640u, 384u);
    terminal_on_window_resized(s_term_test_wh, tgen, 640u, 384u);
    {
        int r, c;
        for (r = 0; r < 6; r++) {
            terminal_putchar('\n');
            for (c = 0; c < 50; c++)
                terminal_putchar((char)('A' + (r % 26)));
        }
        terminal_putchar('\n');
        terminal_putchar('C');
        terminal_putchar('>');
    }
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_OK, "get >255B terminal node");
    TEST_ASSERT(strstr(ts_node.value.text, "C>") != (const char *)0,
                "inline summary preserves active prompt when viewport exceeds 255 bytes");
    TEST_ASSERT(ts_node.value.text_row_offset > 0u,
                "inline summary reports non-zero starting row_offset when truncated");
    {
        char range_buf[128];
        uint32_t rlen = 0u, rcrow = 0u, rccol = 0u, rtot = 0u;
        TEST_ASSERT_EQ(ui_access_read_text_range(ts_id, 0u, 1u, range_buf, sizeof(range_buf),
                                                 &rlen, &rcrow, &rccol, &rtot),
                       UI_ACCESS_OK, "read earliest visible row 0 via range API");
        TEST_ASSERT(strstr(range_buf, "Hi") != (const char *)0,
                    "row 0 output remains accessible via range API beyond 255 bytes");
        TEST_ASSERT_EQ(rccol, 2u, "range API reports exact caret_col on prompt");
        TEST_ASSERT(rcrow >= 8u && rcrow < rtot, "range API reports viewport-absolute caret_row");
        TEST_ASSERT_EQ(ui_access_read_text_range(ts_id, rcrow, 1u, range_buf, sizeof(range_buf),
                                                 &rlen, &rcrow, &rccol, &rtot),
                       UI_ACCESS_OK, "read prompt row via range API");
        TEST_ASSERT_EQ(strcmp(range_buf, "C>"), 0, "range API returns exact active prompt row");
    }

    /* 3c. Provider registration on a minimized window arms dirty bit at owning API
     * so ui_access_flush_dirty_quiet() publishes its text surface even without focus. */
    {
        int w_min = wm_test_create_window_ex("MinimizedTerm", 40, 40, 200, 120, WM_DEFAULT_FLAGS);
        uint32_t g_min = wm_get_window_generation(w_min);
        wm_minimize(w_min);
        ui_access_flush_dirty_quiet();
        TEST_ASSERT_EQ(ui_access_register_text_provider(w_min, g_min,
                                                        uia_busy_close_provider, UIA_NO_RANGE, (void *)0),
                       UI_ACCESS_OK, "register provider on minimized window");
        ui_access_flush_dirty_quiet();
        TEST_ASSERT(ui_access_find_text_surface_node(w_min, g_min) != UI_NODE_ID_NONE,
                    "minimized window text surface published via registration dirty bit");
        /* Range callback self-replace & self-unregister must defer without deadlocking. */
        {
            int sr_mode = 2;
            char sr_buf[16];
            uint32_t sr_len = 0u;
            ui_node_id_t min_ts = ui_access_find_text_surface_node(w_min, g_min);
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_min, g_min,
                                                            uia_noop_snap_provider, uia_self_retire_range_cb, &sr_mode),
                           UI_ACCESS_OK, "replace provider with self-replace ctx");
            ui_access_flush_dirty_quiet();
            min_ts = ui_access_find_text_surface_node(w_min, g_min);
            TEST_ASSERT_EQ(ui_access_read_text_range(min_ts, 0u, 1u, sr_buf, sizeof(sr_buf),
                                                     &sr_len, (uint32_t *)0, (uint32_t *)0, (uint32_t *)0),
                           UI_ACCESS_OK, "range self-replace completes without deadlock");
            sr_mode = 1;
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_min, g_min,
                                                            uia_noop_snap_provider, uia_self_retire_range_cb, &sr_mode),
                           UI_ACCESS_OK, "re-register provider with self-unregister ctx");
            ui_access_flush_dirty_quiet();
            min_ts = ui_access_find_text_surface_node(w_min, g_min);
            TEST_ASSERT_EQ(ui_access_read_text_range(min_ts, 0u, 1u, sr_buf, sizeof(sr_buf),
                                                     &sr_len, (uint32_t *)0, (uint32_t *)0, (uint32_t *)0),
                           UI_ACCESS_OK, "range self-unregister completes without deadlock");
            ui_access_rebuild_window(w_min);
            TEST_ASSERT_EQ(ui_access_find_text_surface_node(w_min, g_min), UI_NODE_ID_NONE,
                           "self-unregistered range provider retired on rebuild");
        }
        (void)ui_access_unregister_text_provider(w_min, g_min);
    }

    /* 4. terminal_close() unregisters provider and retires text surface node. */
    terminal_close();
    terminal_test_set_window_creator((int (*)(void))0);
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(ts_id, &ts_node), UI_ACCESS_ERR_STALE_HANDLE,
                   "closed terminal text surface retired");

    /* 5. Control mutations mark UIA dirty and drain via ui_access_flush_dirty_quiet(). */
    w_ctl = wm_test_create_window_ex("Gallery Host", 20, 20, 320, 200, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w_ctl >= 0, "create control host window");
    g_ctl = wm_get_window_generation(w_ctl);
    wm_focus_window(w_ctl);
    tb = ctrl_create_textbox(w_ctl, 10, 20, 180, 26);
    TEST_ASSERT(tb >= 0, "create textbox");
    ctrl_set_accessible_name(w_ctl, tb, "Search Box");
    ctrl_set_focus(w_ctl, tb);
    ctrl_set_text(w_ctl, tb, "hello");
    ui_access_flush_dirty_quiet();
    tb_id = ui_access_find_control_node(w_ctl, g_ctl, tb,
                                        ctrl_get_generation(w_ctl, tb));
    TEST_ASSERT(tb_id != UI_NODE_ID_NONE, "textbox published via dirty flush");
    TEST_ASSERT_EQ(ui_access_get_node(tb_id, &tb_node), UI_ACCESS_OK, "get flushed textbox");
    TEST_ASSERT_EQ(strcmp(tb_node.name, "Search Box"), 0, "flushed textbox name");
    TEST_ASSERT_EQ(strcmp(tb_node.value.text, "hello"), 0, "flushed textbox value");
    TEST_ASSERT((tb_node.states & UI_STATE_FOCUSED) != 0u, "flushed textbox focused");

    /* 6. Closing an unrelated background window during a busy partial rebuild
     * must not lose its retirement: the owning rebuild drains s_uia_full_dirty. */
    w_fg = wm_test_create_window_ex("FG", 10, 10, 200, 120, WM_DEFAULT_FLAGS);
    w_bg = wm_test_create_window_ex("BG", 60, 60, 200, 120, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w_fg >= 0 && w_bg >= 0, "create fg and bg windows");
    g_fg = wm_get_window_generation(w_fg);
    g_bg = wm_get_window_generation(w_bg);
    ui_access_rebuild_tree();
    bg_id = ui_access_find_window_node(w_bg, g_bg);
    TEST_ASSERT(bg_id != UI_NODE_ID_NONE, "bg window published before busy close");
    bc.bg_win = w_bg;
    bc.fired = 0;
    TEST_ASSERT_EQ(ui_access_register_text_provider(w_fg, g_fg,
                                                    uia_busy_close_provider, UIA_NO_RANGE, &bc),
                   UI_ACCESS_OK, "register busy-close provider on fg");
    {
        uint32_t ret_cnt = ui_access_rebuild_window(w_fg);
        TEST_ASSERT_EQ(ret_cnt, ui_access_get_node_count(),
                       "busy-close rebuild returns final post-drain node count");
    }
    TEST_ASSERT_EQ(bc.fired, 1, "busy-close provider fired during partial rebuild");
    TEST_ASSERT_EQ(ui_access_find_window_node(w_bg, g_bg), UI_NODE_ID_NONE,
                   "bg window retired despite overlapping partial rebuild");
    TEST_ASSERT_EQ(ui_access_get_node(bg_id, &tb_node), UI_ACCESS_ERR_STALE_HANDLE,
                   "bg window stale ID returns STALE_HANDLE");
    (void)ui_access_unregister_text_provider(w_fg, g_fg);

    /* 7. Overlapping callbacks on distinct providers: synchronous cross-provider
     * unregister must return UI_ACCESS_ERR_INVALID without mutating B, while
     * ui_access_retire_text_provider_async() retires B cleanly once B drains. */
    {
        int w_a = wm_test_create_window_ex("CrossA", 10, 10, 180, 100, WM_DEFAULT_FLAGS);
        int w_b = wm_test_create_window_ex("CrossB", 200, 10, 180, 100, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_a >= 0 && w_b >= 0, "create cross-provider windows");
        if (w_a >= 0 && w_b >= 0) {
            uint32_t g_a = wm_get_window_generation(w_a);
            uint32_t g_b = wm_get_window_generation(w_b);
            uia_cross_unreg_ctx_t cu;
            ui_node_id_t ts_a, ts_b;
            int tid_b;
            uint32_t spins;
            char rbuf[16];
            uint32_t rlen = 0u, rcr = 0u, rcc = 0u, rtr = 0u;

            memset(&s_test_gate_b, 0, sizeof(s_test_gate_b));
            atomic_set(&s_test_gate_b.entered, 0);
            atomic_set(&s_test_gate_b.release, 0);
            atomic_set(&s_test_gate_b.done, 0);
            cu.target_wh = w_b;
            cu.target_gen = g_b;
            cu.do_async = 0;
            cu.sync_rc = 0;
            cu.async_rc = -1;

            TEST_ASSERT_EQ(ui_access_register_text_provider(w_a, g_a,
                                                            uia_noop_snap_provider, uia_cross_unreg_range_cb, &cu),
                           UI_ACCESS_OK, "register provider A");
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_b, g_b,
                                                            uia_noop_snap_provider, uia_gate_range_cb, &s_test_gate_b),
                           UI_ACCESS_OK, "register provider B");
            ui_access_rebuild_tree();
            ts_a = ui_access_find_text_surface_node(w_a, g_a);
            ts_b = ui_access_find_text_surface_node(w_b, g_b);
            TEST_ASSERT(ts_a != UI_NODE_ID_NONE && ts_b != UI_NODE_ID_NONE,
                        "both cross-provider text surfaces published");

            /* 7a. Idle target B: synchronous cross-provider unregister from A must be
             * rejected without removing B, leaving B registered and callable. */
            TEST_ASSERT_EQ(ui_access_read_text_range(ts_a, 0u, 1u, rbuf, sizeof(rbuf),
                                                     &rlen, &rcr, &rcc, &rtr),
                           UI_ACCESS_OK, "provider A range callback ran while B idle");
            TEST_ASSERT_EQ(cu.sync_rc, UI_ACCESS_ERR_INVALID,
                           "cross-provider synchronous unregister rejected for idle B");
            ui_access_flush_dirty_quiet();
            TEST_ASSERT(ui_access_find_text_surface_node(w_b, g_b) != UI_NODE_ID_NONE,
                        "idle provider B remains registered after rejected cross-unregister");

            /* 7b. In-flight target B: synchronous unregister rejected, async retirement succeeds. */
            cu.do_async = 1;
            cu.sync_rc = 0;
            cu.async_rc = -1;
            s_test_gate_b.node_id = ts_b;
            tid_b = kthread_create(uia_range_gate_worker, &s_test_gate_b, 0u);
            TEST_ASSERT(tid_b >= 0, "spawn provider B range worker");
            if (tid_b >= 0) {
                for (spins = 0u; spins < 50000u && atomic_read(&s_test_gate_b.entered) == 0; spins++)
                    yield();
                TEST_ASSERT_EQ(atomic_read(&s_test_gate_b.entered), 1, "provider B entered range callback");
                TEST_ASSERT_EQ(ui_access_read_text_range(ts_a, 0u, 1u, rbuf, sizeof(rbuf),
                                                         &rlen, &rcr, &rcc, &rtr),
                               UI_ACCESS_OK, "provider A range callback ran while B in-flight");
                TEST_ASSERT_EQ(cu.sync_rc, UI_ACCESS_ERR_INVALID,
                               "cross-provider synchronous unregister rejected");
                TEST_ASSERT_EQ(cu.async_rc, UI_ACCESS_OK,
                               "cross-provider async retirement accepted");
                atomic_set(&s_test_gate_b.release, 1);
                while (atomic_read(&s_test_gate_b.done) == 0)
                    yield();
                (void)thread_join((uint32_t)tid_b);
                ui_access_flush_dirty_quiet();
                TEST_ASSERT_EQ(ui_access_find_text_surface_node(w_b, g_b), UI_NODE_ID_NONE,
                               "provider B retired and flushed after drain");
            }

            /* 7c. Nested A -> B range callbacks on the same thread: inner B calling
             * synchronous unregister on outer A must be rejected (innermost-only self rule). */
            {
                uia_nested_outer_ctx_t nouter;
                uia_cross_unreg_ctx_t ninner;
                nouter.inner_node = UI_NODE_ID_NONE;
                nouter.inner_rc = -1;
                ninner.target_wh = w_a;
                ninner.target_gen = g_a;
                ninner.do_async = 0;
                ninner.sync_rc = 0;
                ninner.async_rc = -1;

                TEST_ASSERT_EQ(ui_access_register_text_provider(w_a, g_a,
                                                                uia_noop_snap_provider,
                                                                uia_nested_outer_range_cb, &nouter),
                               UI_ACCESS_OK, "re-register outer provider A");
                TEST_ASSERT_EQ(ui_access_register_text_provider(w_b, g_b,
                                                                uia_noop_snap_provider,
                                                                uia_cross_unreg_range_cb, &ninner),
                               UI_ACCESS_OK, "re-register inner provider B");
                ui_access_rebuild_tree();
                ts_a = ui_access_find_text_surface_node(w_a, g_a);
                ts_b = ui_access_find_text_surface_node(w_b, g_b);
                nouter.inner_node = ts_b;
                TEST_ASSERT_EQ(ui_access_read_text_range(ts_a, 0u, 1u, rbuf, sizeof(rbuf),
                                                         &rlen, &rcr, &rcc, &rtr),
                               UI_ACCESS_OK, "nested A->B range read succeeded");
                TEST_ASSERT_EQ(nouter.inner_rc, UI_ACCESS_OK, "inner B range read succeeded");
                TEST_ASSERT_EQ(ninner.sync_rc, UI_ACCESS_ERR_INVALID,
                               "inner B rejected from unregistering outer A");
                ui_access_flush_dirty_quiet();
                TEST_ASSERT(ui_access_find_text_surface_node(w_a, g_a) != UI_NODE_ID_NONE,
                            "outer A remains registered after nested B rejection");
                (void)ui_access_unregister_text_provider(w_b, g_b);
            }
            (void)ui_access_unregister_text_provider(w_a, g_a);
            wm_destroy_window(w_b);
            wm_destroy_window(w_a);
        }
    }

    /* 8. Wildcard unregister (window_gen == 0) with two overlapping in-flight
     * generations on the same window handle must wait for BOTH slots even when
     * the first slot finishes before the second slot. Static contexts ensure
     * workers can never touch expired stack frames on any exit path. */
    {
        int w_r1 = wm_test_create_window_ex("Reuse1", 10, 10, 180, 100, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_r1 >= 0, "create reuse gen1 window");
        if (w_r1 >= 0) {
            uint32_t g_r1 = wm_get_window_generation(w_r1);
            ui_node_id_t ts_r1, ts_r2;
            int w_r2, t1 = -1, t2 = -1, tu = -1;
            uint32_t g_r2, spins;

            memset(&s_test_gate1, 0, sizeof(s_test_gate1));
            memset(&s_test_gate2, 0, sizeof(s_test_gate2));
            memset(&s_test_wsync, 0, sizeof(s_test_wsync));
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_r1, g_r1,
                                                            uia_noop_snap_provider, uia_gate_range_cb, &s_test_gate1),
                           UI_ACCESS_OK, "register gen1 provider");
            ui_access_rebuild_tree();
            ts_r1 = ui_access_find_text_surface_node(w_r1, g_r1);
            TEST_ASSERT(ts_r1 != UI_NODE_ID_NONE, "gen1 text surface published");
            s_test_gate1.node_id = ts_r1;
            t1 = kthread_create(uia_range_gate_worker, &s_test_gate1, 0u);
            TEST_ASSERT(t1 >= 0, "spawn gen1 range worker");
            if (t1 >= 0) {
                for (spins = 0u; spins < 50000u && atomic_read(&s_test_gate1.entered) == 0; spins++)
                    yield();
                TEST_ASSERT_EQ(atomic_read(&s_test_gate1.entered), 1, "gen1 range callback active");
            }

            wm_destroy_window(w_r1);
            w_r2 = wm_test_create_window_ex("Reuse2", 20, 20, 180, 100, WM_DEFAULT_FLAGS);
            g_r2 = (w_r2 >= 0) ? wm_get_window_generation(w_r2) : 0u;
            TEST_ASSERT(w_r2 == w_r1 && g_r2 != 0u && g_r2 != g_r1,
                        "reused window handle with new generation");
            if (t1 >= 0 && w_r2 == w_r1 && g_r2 != 0u && g_r2 != g_r1) {
                TEST_ASSERT_EQ(ui_access_register_text_provider(w_r2, g_r2,
                                                                uia_noop_snap_provider,
                                                                uia_gate_range_cb, &s_test_gate2),
                               UI_ACCESS_OK, "register gen2 provider on same handle");
                ui_access_rebuild_tree();
                ts_r2 = ui_access_find_text_surface_node(w_r2, g_r2);
                TEST_ASSERT(ts_r2 != UI_NODE_ID_NONE, "gen2 text surface published");
                s_test_gate2.node_id = ts_r2;
                t2 = kthread_create(uia_range_gate_worker, &s_test_gate2, 0u);
                TEST_ASSERT(t2 >= 0, "spawn gen2 range worker");
                if (t2 >= 0) {
                    for (spins = 0u; spins < 50000u && atomic_read(&s_test_gate2.entered) == 0; spins++)
                        yield();
                    TEST_ASSERT_EQ(atomic_read(&s_test_gate2.entered), 1, "gen2 range callback active");

                    s_test_wsync.win_handle = w_r1;
                    s_test_wsync.win_gen = 0u;
                    s_test_wsync.unreg_rc = -1;
                    atomic_set(&s_test_wsync.unreg_done, 0);
                    tu = kthread_create(uia_unreg_worker, &s_test_wsync, 0u);
                    TEST_ASSERT(tu >= 0, "spawn wildcard unregister worker");
                    if (tu >= 0) {
                        for (spins = 0u; spins < 50000u && ui_access_test_provider_waiter_count(w_r1) < 2u; spins++)
                            yield();
                        TEST_ASSERT_EQ(ui_access_test_provider_waiter_count(w_r1), 2u,
                                       "wildcard unregister attached waiters to both generations");
                        TEST_ASSERT_EQ(atomic_read(&s_test_wsync.unreg_done), 0,
                                       "wildcard unregister blocks while both generations active");

                        /* Release gen1 first; wildcard unregister must still wait for gen2. */
                        atomic_set(&s_test_gate1.release, 1);
                        while (atomic_read(&s_test_gate1.done) == 0)
                            yield();
                        TEST_ASSERT_EQ(ui_access_test_provider_waiter_count(w_r1), 1u,
                                       "one waiter remains attached after gen1 drains");
                        TEST_ASSERT_EQ(atomic_read(&s_test_wsync.unreg_done), 0,
                                       "wildcard unregister still blocks after gen1 drains while gen2 active");
                    }
                }
            }
            /* Always release, drain, and join EVERY launched worker before teardown. */
            atomic_set(&s_test_gate1.release, 1);
            atomic_set(&s_test_gate2.release, 1);
            if (t1 >= 0) {
                while (atomic_read(&s_test_gate1.done) == 0)
                    yield();
                (void)thread_join((uint32_t)t1);
            }
            if (t2 >= 0) {
                while (atomic_read(&s_test_gate2.done) == 0)
                    yield();
                (void)thread_join((uint32_t)t2);
            }
            if (tu >= 0) {
                while (atomic_read(&s_test_wsync.unreg_done) == 0)
                    yield();
                (void)thread_join((uint32_t)tu);
                TEST_ASSERT_EQ(s_test_wsync.unreg_rc, UI_ACCESS_OK,
                               "wildcard unregister completed with OK after both generations drained");
            } else {
                (void)ui_access_unregister_text_provider(w_r1, 0u);
            }
            if (w_r2 >= 0)
                wm_destroy_window(w_r2);
        }
    }

    /* 9. Range read boundary checks: overflow clamping, short buffer -> NO_SPACE with
     * required length, exact fit, inline fallback row slicing, and retired rejection. */
    {
        int w_fb = wm_test_create_window_ex("RangeFB", 10, 10, 200, 120, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_fb >= 0, "create fallback range window");
        if (w_fb >= 0) {
            uint32_t g_fb = wm_get_window_generation(w_fb);
            ui_node_id_t fb_id;
            char fbuf[32];
            uint32_t flen = 0u, fcr = 0u, fcc = 0u, ftr = 0u;

            TEST_ASSERT_EQ(ui_access_register_text_provider(w_fb, g_fb,
                                                            uia_fallback_offset_snap_provider, UIA_NO_RANGE, (void *)0),
                           UI_ACCESS_OK, "register fallback provider without range_fn");
            ui_access_rebuild_tree();
            fb_id = ui_access_find_text_surface_node(w_fb, g_fb);
            TEST_ASSERT(fb_id != UI_NODE_ID_NONE, "fallback text surface published");

            /* Zero rows returns empty OK */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 0u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_OK, "fallback zero-row read succeeds");
            TEST_ASSERT_EQ(flen, 0u, "fallback zero-row read empty");
            /* Row before inline text_row_offset returns NOT_FOUND */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 0u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_NOT_FOUND, "fallback rejects row before text_row_offset");
            /* Exact single row slice */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 3u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_OK, "fallback slices row 3");
            TEST_ASSERT_EQ(strcmp(fbuf, "L3"), 0, "fallback row 3 exact text");
            /* Short buffer returns NO_SPACE with required byte length */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 2u, fbuf, 3u,
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_NO_SPACE, "fallback short buffer returns NO_SPACE");
            TEST_ASSERT_EQ(flen, 5u, "fallback short buffer reports required length 5");
            /* Exact fit succeeds */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 2u, fbuf, 6u,
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_OK, "fallback exact fit succeeds");
            TEST_ASSERT_EQ(strcmp(fbuf, "L2\nL3"), 0, "fallback exact fit content");
            /* Overflow row_count clamped cleanly */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 0xFFFFFFFFu, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_OK, "fallback overflow row_count clamped");
            TEST_ASSERT_EQ(strcmp(fbuf, "L2\nL3"), 0, "fallback overflow clamped content");
            /* Out-of-range non-empty requests return NOT_FOUND (distinct from row_count==0 OK) */
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 4u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_NOT_FOUND, "fallback rejects start_row == total_rows");
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 0xFFFFFFFFu, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_NOT_FOUND, "fallback rejects start_row == UINT32_MAX");
            /* Replacing provider before dirty flush must reject stale node ID (without & with range_fn) */
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_fb, g_fb,
                                                            uia_noop_snap_provider, UIA_NO_RANGE, (void *)0),
                           UI_ACCESS_OK, "replace fallback provider without range_fn before flush");
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_STALE_HANDLE, "replaced provider without range_fn rejects stale node");
            TEST_ASSERT_EQ(ui_access_register_text_provider(w_fb, g_fb,
                                                            uia_noop_snap_provider, uia_self_retire_range_cb,
                                                            (void *)0),
                           UI_ACCESS_OK, "replace with a provider that has range_fn before flush");
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 0u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_STALE_HANDLE, "replaced provider with range_fn rejects stale node");
            /* Retired provider (before dirty flush) must NOT serve stale inline text */
            TEST_ASSERT_EQ(ui_access_retire_text_provider_async(w_fb, g_fb),
                           UI_ACCESS_OK, "retire fallback provider");
            TEST_ASSERT_EQ(ui_access_read_text_range(fb_id, 2u, 1u, fbuf, sizeof(fbuf),
                                                     &flen, &fcr, &fcc, &ftr),
                           UI_ACCESS_ERR_NOT_FOUND, "retired provider rejects range read before flush");
            wm_destroy_window(w_fb);
        }

        /* Terminal range overflow + out-of-range + short buffer + exact fit */
        s_term_test_wh = -1;
        terminal_test_set_window_creator(uia_test_create_term_window);
        TEST_ASSERT_EQ(terminal_open(), 0, "reopen terminal for range boundary checks");
        TEST_ASSERT(s_term_test_wh >= 0, "reopened terminal supplied valid test window handle");
        if (s_term_test_wh >= 0) {
            uint32_t tg = wm_get_window_generation(s_term_test_wh);
            ui_node_id_t tid_node;
            char sbuf[128];
            uint32_t slen = 0u, scr = 0u, scc = 0u, str = 0u;
            terminal_puts("\nOVERFLOW_ROW1\nOVERFLOW_ROW2", 28);
            ui_access_rebuild_window(s_term_test_wh);
            tid_node = ui_access_find_text_surface_node(s_term_test_wh, tg);
            TEST_ASSERT(tid_node != UI_NODE_ID_NONE, "terminal node ready for range checks");
            /* Overflow start_row=1 + UINT32_MAX must clamp and return remaining rows */
            TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, 1u, 0xFFFFFFFFu, sbuf, sizeof(sbuf),
                                                     &slen, &scr, &scc, &str),
                           UI_ACCESS_OK, "terminal range overflow row_count clamped");
            TEST_ASSERT(slen > 0u && strstr(sbuf, "OVERFLOW_ROW2") != (char *)0,
                        "terminal overflow range includes trailing rows");
            /* Out-of-range non-empty requests return NOT_FOUND */
            TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, str, 1u, sbuf, sizeof(sbuf),
                                                     &slen, &scr, &scc, &str),
                           UI_ACCESS_ERR_NOT_FOUND, "terminal rejects start_row == total_rows");
            TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, 0xFFFFFFFFu, 1u, sbuf, sizeof(sbuf),
                                                     &slen, &scr, &scc, &str),
                           UI_ACCESS_ERR_NOT_FOUND, "terminal rejects start_row == UINT32_MAX");
            /* Short buffer returns NO_SPACE with exact required length */
            {
                uint32_t full_len = 0u, req = 0u;
                TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, 1u, 0xFFFFFFFFu, sbuf, sizeof(sbuf),
                                                         &full_len, &scr, &scc, &str),
                               UI_ACCESS_OK, "terminal full range length baseline");
                TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, 1u, 0xFFFFFFFFu, sbuf, 8u,
                                                         &req, &scr, &scc, &str),
                               UI_ACCESS_ERR_NO_SPACE, "terminal short buffer returns NO_SPACE");
                TEST_ASSERT_EQ(req, full_len, "terminal short buffer reports exact required length");
                TEST_ASSERT(req + 1u <= sizeof(sbuf), "required length fits in test buffer");
                TEST_ASSERT_EQ(ui_access_read_text_range(tid_node, 1u, 0xFFFFFFFFu, sbuf, req + 1u,
                                                         &slen, &scr, &scc, &str),
                               UI_ACCESS_OK, "terminal exact-fit buffer succeeds");
                TEST_ASSERT_EQ(slen, req, "terminal exact-fit length matches");
            }
            terminal_close();
        }
        terminal_test_set_window_creator((int (*)(void))0);
    }

    uia_test_teardown();
}

/* ---- Registration, refresh order, focus fallback and ownership ---- */

static ui_node_id_t uia_ctrl_node(int w, int ctrl)
{
    return ui_access_find_control_node(w, wm_get_window_generation(w), ctrl,
                                       ctrl_get_generation(w, ctrl));
}

typedef struct {
    uia_range_gate_t gate;
    int              replace_rc;
} uia_revive_ctx_t;

static uia_revive_ctx_t s_test_revive;

/* Waits at the gate, then tries to replace its own registration. */
static int uia_gate_then_replace_range_cb(int32_t window_handle, uint32_t window_gen,
                                          uint32_t start_row, uint32_t row_count,
                                          char *out_buf, uint32_t out_cap,
                                          uint32_t *out_len, uint32_t *out_caret_row,
                                          uint32_t *out_caret_col, uint32_t *out_total_rows,
                                          void *ctx)
{
    uia_revive_ctx_t *r = (uia_revive_ctx_t *)ctx;
    int rc = uia_gate_range_cb(window_handle, window_gen, start_row, row_count, out_buf, out_cap,
                               out_len, out_caret_row, out_caret_col, out_total_rows, &r->gate);

    r->replace_rc = ui_access_register_text_provider(window_handle, window_gen,
                                                     uia_noop_snap_provider,
                                                     uia_gate_range_cb, &s_test_gate1);
    return rc;
}

static void test_uia_provider_replacement_is_whole_and_removal_final(void)
{
    int w;
    uint32_t g, spins;
    ui_node_id_t ts;
    char buf[16];
    uint32_t len = 0u;
    int t_read, t_un = -1;

    uia_test_setup();
    w = wm_test_create_window_ex("Revive", 10, 10, 200, 120, WM_DEFAULT_FLAGS);
    g = wm_get_window_generation(w);

    /* A self-replacement with no removal pending takes effect whole: the new range callback
     * runs, with the new context. */
    memset(&s_test_revive, 0, sizeof(s_test_revive));
    memset(&s_test_gate1, 0, sizeof(s_test_gate1));
    atomic_set(&s_test_revive.gate.release, 1);
    atomic_set(&s_test_gate1.release, 1);
    TEST_ASSERT_EQ(ui_access_register_text_provider(w, g, uia_noop_snap_provider,
                                                    uia_gate_then_replace_range_cb, &s_test_revive),
                   UI_ACCESS_OK, "register self-replacing provider");
    ui_access_rebuild_window(w);
    ts = ui_access_find_text_surface_node(w, g);
    TEST_ASSERT_EQ(ui_access_read_text_range(ts, 0u, 1u, buf, sizeof(buf), &len, (uint32_t *)0,
                                             (uint32_t *)0, (uint32_t *)0),
                   UI_ACCESS_OK, "self-replacing range read");
    TEST_ASSERT_EQ(s_test_revive.replace_rc, UI_ACCESS_OK, "self-replacement accepted");
    ui_access_rebuild_window(w);
    ts = ui_access_find_text_surface_node(w, g);
    TEST_ASSERT_EQ(ui_access_read_text_range(ts, 0u, 1u, buf, sizeof(buf), &len, (uint32_t *)0,
                                             (uint32_t *)0, (uint32_t *)0),
                   UI_ACCESS_OK, "range read through the replacement");
    TEST_ASSERT_EQ(atomic_read(&s_test_gate1.entered), 1,
                   "replacement range callback ran with the replacement context");

    /* Once another thread has asked for removal, the callback cannot revive the registration. */
    memset(&s_test_revive, 0, sizeof(s_test_revive));
    memset(&s_test_wsync, 0, sizeof(s_test_wsync));
    TEST_ASSERT_EQ(ui_access_register_text_provider(w, g, uia_noop_snap_provider,
                                                    uia_gate_then_replace_range_cb, &s_test_revive),
                   UI_ACCESS_OK, "register provider to be removed");
    ui_access_rebuild_window(w);
    s_test_revive.gate.node_id = ui_access_find_text_surface_node(w, g);
    t_read = kthread_create(uia_range_gate_worker, &s_test_revive.gate, 0u);
    TEST_ASSERT(t_read >= 0, "spawn range reader");
    if (t_read >= 0) {
        for (spins = 0u; spins < 50000u && atomic_read(&s_test_revive.gate.entered) == 0; spins++)
            yield();
        s_test_wsync.win_handle = w;
        s_test_wsync.win_gen = g;
        s_test_wsync.unreg_rc = -1;
        t_un = kthread_create(uia_unreg_worker, &s_test_wsync, 0u);
        TEST_ASSERT(t_un >= 0, "spawn unregister worker");
        if (t_un >= 0) {
            for (spins = 0u; spins < 50000u && ui_access_test_provider_waiter_count(w) == 0u; spins++)
                yield();
            TEST_ASSERT_EQ(ui_access_test_provider_waiter_count(w), 1u, "unregister is waiting");
        }
        atomic_set(&s_test_revive.gate.release, 1);
        while (atomic_read(&s_test_revive.gate.done) == 0)
            yield();
        (void)thread_join((uint32_t)t_read);
        if (t_un >= 0) {
            while (atomic_read(&s_test_wsync.unreg_done) == 0)
                yield();
            (void)thread_join((uint32_t)t_un);
            TEST_ASSERT_EQ(s_test_wsync.unreg_rc, UI_ACCESS_OK, "unregister completed");
            TEST_ASSERT_EQ(s_test_revive.replace_rc, UI_ACCESS_ERR_STALE_HANDLE,
                           "replacement refused after removal was requested");
            ui_access_flush_dirty_quiet();
            TEST_ASSERT_EQ(ui_access_find_text_surface_node(w, g), UI_NODE_ID_NONE,
                           "removed provider stays removed");
        }
    }
    uia_test_teardown();
}

typedef struct {
    int          fired;
    int          made_win;
    int          dead_win;
    uint32_t     dead_gen;
    ui_node_id_t dead_node;
    int          dead_rc;
} uia_busy_make_ctx_t;

static void uia_custom_desc(ui_node_desc_t *d, ui_node_id_t parent, int w, uint32_t g,
                            int32_t item, ui_state_t extra)
{
    memset(d, 0, sizeof(*d));
    d->parent_id = parent;
    d->owner_kind = UI_OWNER_CUSTOM;
    d->window_handle = w;
    d->window_gen = g;
    d->item_id = item;
    d->item_gen = 1u;
    d->role = UI_ROLE_MENU_ITEM;
    d->states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE | extra;
    d->x = 60;
    d->y = 60;
    d->w = 40u;
    d->h = 20u;
    d->name = "Custom";
}

/* Runs while a rebuild is busy: destroys a window the tree still shows, or makes a hidden one. */
static int uia_busy_make_provider(int32_t window_handle, uint32_t window_gen,
                                  ui_text_surface_snapshot_t *out, void *ctx)
{
    uia_busy_make_ctx_t *m = (uia_busy_make_ctx_t *)ctx;

    if (!m->fired) {
        ui_node_desc_t d;

        m->fired = 1;
        if (m->dead_win < 0) {
            m->made_win = wm_test_create_window_ex("Hidden", 30, 30, 160, 90,
                                                   WM_DEFAULT_FLAGS & ~(uint32_t)WM_FLAG_VISIBLE);
            return uia_noop_snap_provider(window_handle, window_gen, out, (void *)0);
        }
        wm_destroy_window(m->dead_win);
        uia_custom_desc(&d, m->dead_node, m->dead_win, m->dead_gen, 900, 0);
        m->dead_rc = ui_access_upsert_node(&d, (ui_node_id_t *)0);
    }
    return uia_noop_snap_provider(window_handle, window_gen, out, (void *)0);
}

static void test_uia_refresh_order_and_drains(void)
{
    uia_busy_make_ctx_t mk;
    int w[3];
    uint32_t g[3], count = 0u, i, builds, rev0 = 0u, rev1 = 0u;
    ui_node_id_t ids[8];
    ui_node_id_t desk = UI_NODE_ID_NONE;
    ui_node_desc_t d;
    ui_node_t n;
    int btn, tb;
    int32_t fw;
    uint32_t fg;

    uia_test_setup();
    for (i = 0u; i < 3u; i++) {
        w[i] = wm_test_create_window_ex("Order", 10 + (int32_t)i * 20, 10, 300, 200, WM_DEFAULT_FLAGS);
        g[i] = wm_get_window_generation(w[i]);
    }
    btn = ctrl_create_button(w[0], 10, 10, 60, 20, "Go", (ctrl_click_fn)0);
    tb = ctrl_create_textbox(w[2], 10, 10, 120, 24);
    wm_focus_window(w[2]);
    ctrl_set_focus(w[2], tb);
    uia_custom_desc(&d, UI_NODE_ID_ROOT, -1, 0u, 700, 0);
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &desk), UI_ACCESS_OK, "desktop custom node");
    ui_access_rebuild_tree();

    /* Refreshing any one window keeps the order a full rebuild gives. */
    ui_access_rebuild_window(w[0]);
    ui_access_rebuild_window(w[1]);
    ui_access_rebuild_window(w[0]);
    TEST_ASSERT_EQ(ui_access_get_children_ids(UI_NODE_ID_ROOT, ids, 8u, &count), UI_ACCESS_OK,
                   "desktop children");
    TEST_ASSERT_EQ(count, 4u, "three windows and one custom node");
    for (i = 0u; i < 3u && count == 4u; i++) {
        TEST_ASSERT_EQ(ids[i], ui_access_find_window_node(w[i], g[i]), "windows stay in handle order");
        TEST_ASSERT_EQ(ui_access_get_node(ids[i], &n), UI_ACCESS_OK, "get ordered window");
        TEST_ASSERT_EQ(n.sibling_index, i, "sibling index matches the order");
    }
    if (count == 4u)
        TEST_ASSERT_EQ(ids[3], desk, "desktop custom node follows the windows");

    /* A background refresh leaves the unchanged focused window alone, and picks up a change. */
    builds = ui_access_test_window_builds();
    ui_access_rebuild_window(w[0]);
    TEST_ASSERT_EQ(ui_access_test_window_builds() - builds, 1u, "only the refreshed window is built");
    ctrl_set_text(w[2], tb, "typed");
    builds = ui_access_test_window_builds();
    ui_access_rebuild_window(w[0]);
    TEST_ASSERT_EQ(ui_access_test_window_builds() - builds, 2u, "a changed focused window is built too");
    ui_access_flush_dirty_quiet();

    /* Setting text in the focused textbox moves its caret, so keys captured before it are retired;
     * setting the same text again moves nothing. */
    wm_snapshot_focused_target(&fw, &fg, &rev0);
    ctrl_set_text(w[2], tb, "longer text");
    wm_snapshot_focused_target(&fw, &fg, &rev1);
    TEST_ASSERT_EQ(rev1, rev0 + 1u, "moved caret advances the input revision");
    ctrl_set_text(w[2], tb, "LONGER TEXT");
    wm_snapshot_focused_target(&fw, &fg, &rev0);
    TEST_ASSERT_EQ(rev0, rev1, "unmoved caret keeps the input revision");

    /* A change that asks for no repaint is drained by the idle path, at most once a frame. */
    ui_access_flush_dirty_quiet();
    ctrl_set_accessible_name(w[0], btn, "First");
    ui_access_flush_dirty_idle(1000000000ULL);
    TEST_ASSERT_EQ(ui_access_get_node(uia_ctrl_node(w[0], btn), &n),
                   UI_ACCESS_OK, "get named button");
    TEST_ASSERT_EQ(strcmp(n.name, "First"), 0, "idle drain publishes the name");
    ctrl_set_accessible_name(w[0], btn, "Second");
    ui_access_flush_dirty_idle(1001000000ULL);
    (void)ui_access_get_node(uia_ctrl_node(w[0], btn), &n);
    TEST_ASSERT_EQ(strcmp(n.name, "First"), 0, "a second drain waits for the next frame");
    ui_access_flush_dirty_idle(1020000000ULL);
    (void)ui_access_get_node(uia_ctrl_node(w[0], btn), &n);
    TEST_ASSERT_EQ(strcmp(n.name, "Second"), 0, "the next frame publishes it");

    /* A hidden window made while a rebuild is busy is published by the next drain. Nothing else
     * marks the tree dirty here, so the creation must. */
    memset(&mk, 0, sizeof(mk));
    mk.made_win = -1;
    mk.dead_win = -1;
    TEST_ASSERT_EQ(ui_access_register_text_provider(w[0], g[0], uia_busy_make_provider,
                                                    UIA_NO_RANGE, &mk),
                   UI_ACCESS_OK, "register window-making provider");
    ui_access_rebuild_window(w[0]);
    TEST_ASSERT(mk.made_win >= 0, "provider made a window during the rebuild");
    ui_access_flush_dirty_quiet();
    TEST_ASSERT(mk.made_win >= 0 &&
                ui_access_find_window_node(mk.made_win, wm_get_window_generation(mk.made_win)) !=
                    UI_NODE_ID_NONE, "hidden window made during a rebuild is published");

    /* A custom node cannot be hung on a window the tree shows but the WM has retired. */
    mk.dead_win = w[1];
    mk.dead_gen = g[1];
    mk.dead_node = ui_access_find_window_node(w[1], g[1]);
    mk.fired = 0;
    ui_access_rebuild_window(w[0]);
    TEST_ASSERT_EQ(mk.fired, 1, "provider ran during the rebuild");
    TEST_ASSERT_EQ(mk.dead_rc, UI_ACCESS_ERR_STALE_HANDLE, "upsert on a retired window is stale");
    (void)ui_access_unregister_text_provider(w[0], g[0]);
    uia_test_teardown();
}

static void test_uia_focus_fallback_and_declared_focus(void)
{
    int w, tb, far_tb;
    uint32_t g, i;
    ui_node_id_t wid, tb_id, far_id, menu = UI_NODE_ID_NONE, leaf = UI_NODE_ID_NONE;
    ui_node_desc_t dm, dl;
    ui_node_t n;

    uia_test_setup();
    w = wm_test_create_window_ex("Focus", 20, 20, 300, 200, WM_DEFAULT_FLAGS);
    g = wm_get_window_generation(w);
    tb = ctrl_create_textbox(w, 10, 10, 120, 24);
    far_tb = ctrl_create_textbox(w, 10, 900, 120, 24);
    wm_focus_window(w);
    ctrl_set_focus(w, tb);
    ui_access_rebuild_tree();
    wid = ui_access_find_window_node(w, g);
    tb_id = uia_ctrl_node(w, tb);
    far_id = uia_ctrl_node(w, far_tb);
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb_id, "textbox focused");

    /* Focus held by custom content goes back to the focused control when it is hidden or removed. */
    uia_custom_desc(&dm, wid, w, g, 800, UI_STATE_FOCUSED);
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, &menu), UI_ACCESS_OK, "focused custom node");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), menu, "custom node takes focus");
    dm.states &= ~(ui_state_t)UI_STATE_VISIBLE;
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, (ui_node_id_t *)0), UI_ACCESS_OK, "hide custom node");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb_id, "hiding returns focus to the textbox");
    dm.states |= UI_STATE_VISIBLE;
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, (ui_node_id_t *)0), UI_ACCESS_OK, "show custom node");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), menu, "showing it takes focus again");
    TEST_ASSERT_EQ(ui_access_remove_subtree(menu), UI_ACCESS_OK, "remove custom node");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb_id, "removal returns focus to the textbox");

    /* After a resize invalidates a menu, its focused item is republished before the menu: the
     * item has focus once the menu is back. */
    uia_custom_desc(&dm, wid, w, g, 801, 0);
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, &menu), UI_ACCESS_OK, "menu");
    uia_custom_desc(&dl, menu, w, g, 802, UI_STATE_FOCUSED);
    TEST_ASSERT_EQ(ui_access_upsert_node(&dl, &leaf), UI_ACCESS_OK, "focused menu item");
    wm_resize_window(w, 320u, 220u);
    ui_access_rebuild_window(w);
    TEST_ASSERT(ui_access_get_focused_node_id() != leaf, "resize invalidates the item");
    TEST_ASSERT_EQ(ui_access_upsert_node(&dl, (ui_node_id_t *)0), UI_ACCESS_OK, "republish item first");
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, (ui_node_id_t *)0), UI_ACCESS_OK, "republish menu second");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), leaf, "declared focus returns with the menu");
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), leaf, "a full rebuild keeps it");

    /* Updating unfocused leaves in place leaves focus where it is. */
    uia_custom_desc(&dm, wid, w, g, 803, 0);
    for (i = 0u; i < 3u; i++) {
        dm.x = (int32_t)(60u + i);
        TEST_ASSERT_EQ(ui_access_upsert_node(&dm, &menu), UI_ACCESS_OK, "update leaf");
    }
    TEST_ASSERT_EQ(ui_access_get_node(menu, &n), UI_ACCESS_OK, "get updated leaf");
    TEST_ASSERT_EQ(n.x, 62, "update is published");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), leaf, "leaf updates keep focus");

    /* A control claiming focus supersedes the declared custom focus; one outside the client area
     * is offscreen, yet still reported focused because keys reach it. */
    TEST_ASSERT_EQ(ui_access_get_node(far_id, &n), UI_ACCESS_OK, "get clipped textbox");
    TEST_ASSERT((n.states & UI_STATE_VISIBLE) == 0u && (n.states & UI_STATE_OFFSCREEN) != 0u,
                "clipped control is offscreen");
    ctrl_set_focus(w, far_tb);
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), far_id, "keyboard owner is reported focused");
    uia_test_teardown();
}

static void test_uia_inventory_ids_are_kept_whole(void)
{
    static char id200[202];
    int w, btn;
    uint32_t g, i;
    ui_node_t n;
    ui_node_desc_t d;

    uia_test_setup();
    for (i = 0u; i < 201u; i++)
        id200[i] = (char)('a' + (int)(i % 26u));
    id200[200] = '\0';
    w = wm_test_create_window_ex("Inventory", 20, 20, 300, 200, WM_DEFAULT_FLAGS);
    g = wm_get_window_generation(w);
    btn = ctrl_create_button(w, 10, 10, 60, 20, "Go", (ctrl_click_fn)0);
    TEST_ASSERT_EQ(wm_set_window_accessible_metadata(w, "Desc", id200), 0, "200-character window id");
    TEST_ASSERT_EQ(ctrl_set_inventory_id(w, btn, id200), 0, "200-character control id");
    ui_access_rebuild_window(w);
    TEST_ASSERT_EQ(ui_access_get_node(ui_access_find_window_node(w, g), &n), UI_ACCESS_OK, "get window");
    TEST_ASSERT_EQ(strcmp(n.inventory_id, id200), 0, "window id is whole");
    TEST_ASSERT_EQ(ui_access_get_node(uia_ctrl_node(w, btn), &n), UI_ACCESS_OK, "get button");
    TEST_ASSERT_EQ(strcmp(n.inventory_id, id200), 0, "control id is whole");

    /* Reusing the caller's buffer changes nothing that was registered. */
    id200[0] = 'Z';
    ctrl_set_accessible_name(w, btn, "Renamed");
    ui_access_rebuild_window(w);
    (void)ui_access_get_node(uia_ctrl_node(w, btn), &n);
    TEST_ASSERT_EQ(strcmp(n.name, "Renamed"), 0, "button republished");
    TEST_ASSERT_EQ(n.inventory_id[0], 'a', "control keeps its own copy of the id");

    id200[200] = 'z';
    id200[201] = '\0';
    TEST_ASSERT(wm_set_window_accessible_metadata(w, "Desc", id200) != 0, "201 characters refused: window");
    TEST_ASSERT(ctrl_set_inventory_id(w, btn, id200) != 0, "201 characters refused: control");
    uia_custom_desc(&d, ui_access_find_window_node(w, g), w, g, 850, 0);
    d.inventory_id = id200;
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_ERR_INVALID,
                   "201 characters refused: custom node");
    uia_test_teardown();
}

typedef struct {
    int        w;
    uint32_t   g;
    atomic_t   done;
    int        rc;
} uia_replacer_t;

static uia_replacer_t s_test_replacer;

static void uia_replacer_worker(void *arg)
{
    uia_replacer_t *r = (uia_replacer_t *)arg;

    r->rc = ui_access_register_text_provider(r->w, r->g, uia_noop_snap_provider,
                                             uia_gate_range_cb, &s_test_gate2);
    atomic_set(&r->done, 1);
}

static void test_uia_waiting_replacement_yields_to_window_close(void)
{
    int w, t_read, t_rep;
    uint32_t g, spins;

    uia_test_setup();
    w = wm_test_create_window_ex("Closing", 10, 10, 200, 120, WM_DEFAULT_FLAGS);
    g = wm_get_window_generation(w);
    memset(&s_test_gate1, 0, sizeof(s_test_gate1));
    memset(&s_test_gate2, 0, sizeof(s_test_gate2));
    memset(&s_test_replacer, 0, sizeof(s_test_replacer));
    TEST_ASSERT_EQ(ui_access_register_text_provider(w, g, uia_noop_snap_provider,
                                                    uia_gate_range_cb, &s_test_gate1),
                   UI_ACCESS_OK, "register gated provider");
    ui_access_rebuild_window(w);
    s_test_gate1.node_id = ui_access_find_text_surface_node(w, g);
    t_read = kthread_create(uia_range_gate_worker, &s_test_gate1, 0u);
    TEST_ASSERT(t_read >= 0, "spawn range reader");
    if (t_read >= 0) {
        for (spins = 0u; spins < 50000u && atomic_read(&s_test_gate1.entered) == 0; spins++)
            yield();
        s_test_replacer.w = w;
        s_test_replacer.g = g;
        t_rep = kthread_create(uia_replacer_worker, &s_test_replacer, 0u);
        TEST_ASSERT(t_rep >= 0, "spawn replacer");
        if (t_rep >= 0) {
            for (spins = 0u; spins < 50000u && ui_access_test_provider_waiter_count(w) == 0u; spins++)
                yield();
            TEST_ASSERT_EQ(ui_access_test_provider_waiter_count(w), 1u, "replacement is waiting");
        }
        /* The removal a closing window asks for, while the window itself is still there. */
        TEST_ASSERT_EQ(ui_access_retire_text_provider_async(w, g), UI_ACCESS_OK, "retire provider");
        atomic_set(&s_test_gate1.release, 1);
        while (atomic_read(&s_test_gate1.done) == 0)
            yield();
        (void)thread_join((uint32_t)t_read);
        if (t_rep >= 0) {
            while (atomic_read(&s_test_replacer.done) == 0)
                yield();
            (void)thread_join((uint32_t)t_rep);
            TEST_ASSERT_EQ(s_test_replacer.rc, UI_ACCESS_ERR_STALE_HANDLE,
                           "a removal during the wait wins");
            ui_access_rebuild_window(w);
            TEST_ASSERT_EQ(ui_access_find_text_surface_node(w, g), UI_NODE_ID_NONE,
                           "nothing was reinstalled");
        }
    }
    wm_destroy_window(w);
    TEST_ASSERT_EQ(ui_access_register_text_provider(w, g, uia_noop_snap_provider, UIA_NO_RANGE,
                                                    (void *)0),
                   UI_ACCESS_ERR_STALE_HANDLE, "a closed window takes no provider");
    uia_test_teardown();
}

typedef struct {
    int            w;
    uint32_t       g;
    int            ctrl;
    ui_node_desc_t desc;
    ui_node_id_t   id;
} uia_hook_ctx_t;

static uia_hook_ctx_t s_test_hook;

static void uia_hook_focus_other(void)
{
    ctrl_set_focus(s_test_hook.w, s_test_hook.ctrl);
}

static void uia_hook_newer_declaration(void)
{
    ctrl_set_focus(s_test_hook.w, s_test_hook.ctrl);
    ui_access_rebuild_window(s_test_hook.w);
    (void)ui_access_upsert_node(&s_test_hook.desc, &s_test_hook.id);
}

static void uia_hook_resize(void)
{
    wm_resize_window(s_test_hook.w, 340u, 240u);
    ui_access_rebuild_window(s_test_hook.w);
    ui_access_flush_dirty_quiet();
}

static void uia_hook_move(void)
{
    wm_move_window(s_test_hook.w, 70, 50);
    ui_access_rebuild_window(s_test_hook.w);
    ui_access_flush_dirty_quiet();
}

static void test_uia_late_input_and_publication_lose(void)
{
    int w, ta, tb;
    uint32_t g, gen = 0u, rev0 = 0u, rev1 = 0u;
    int32_t wh = -1;
    ui_node_id_t wid, id_a = UI_NODE_ID_NONE, menu = UI_NODE_ID_NONE;
    ui_node_desc_t da, dm;
    ui_node_t n;

    uia_test_setup();
    w = wm_test_create_window_ex("Late", 20, 20, 300, 200, WM_DEFAULT_FLAGS);
    g = wm_get_window_generation(w);
    ta = ctrl_create_textbox(w, 10, 10, 120, 24);
    tb = ctrl_create_textbox(w, 10, 50, 120, 24);
    wm_focus_window(w);
    ctrl_set_text(w, ta, "alpha");
    ctrl_set_focus(w, ta);

    /* A key captured for textbox A edits nothing once B has focus. */
    wm_snapshot_focused_target(&wh, &gen, &rev0);
    ctrl_set_focus(w, tb);
    TEST_ASSERT_EQ(ctrl_handle_key_for(w, g, rev0, 'x'), CTRL_KEY_STALE, "late key is refused");
    TEST_ASSERT_EQ(ctrl_get_text(w, tb)[0], '\0', "late key edits nothing");
    wm_snapshot_focused_target(&wh, &gen, &rev0);
    TEST_ASSERT_EQ(ctrl_handle_key_for(w, g, rev0, 'y'), 1, "current key is taken");
    TEST_ASSERT_EQ(strcmp(ctrl_get_text(w, tb), "y"), 0, "current key edits the textbox");

    /* A click on A still being measured when B takes focus leaves B's queued keys valid. */
    s_test_hook.w = w;
    s_test_hook.g = g;
    s_test_hook.ctrl = tb;
    ctrl_test_set_click_hook(uia_hook_focus_other);
    wm_snapshot_focused_target(&wh, &gen, &rev0);
    (void)ctrl_handle_mouse(w, 14, 20, 1u);
    wm_snapshot_focused_target(&wh, &gen, &rev1);
    TEST_ASSERT_EQ(rev1, rev0 + 2u, "only the two focus changes advance the revision");
    (void)ctrl_handle_mouse(w, 14, 20, 0u);

    /* Focus declared before a control and then node B took over does not displace B. */
    ui_access_rebuild_tree();
    wid = ui_access_find_window_node(w, g);
    uia_custom_desc(&s_test_hook.desc, wid, w, g, 911, UI_STATE_FOCUSED);
    uia_custom_desc(&da, wid, w, g, 910, UI_STATE_FOCUSED);
    ui_access_test_set_upsert_hook(uia_hook_newer_declaration);
    TEST_ASSERT_EQ(ui_access_upsert_node(&da, &id_a), UI_ACCESS_OK, "late declaration");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), s_test_hook.id, "newer declaration holds");
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), s_test_hook.id, "and survives a full rebuild");

    /* A declaration that cannot take focus yet still ends the previous one, rebuilt or not. */
    uia_custom_desc(&dm, wid, w, g, 912, 0);
    dm.states &= ~(ui_state_t)UI_STATE_VISIBLE;
    TEST_ASSERT_EQ(ui_access_upsert_node(&dm, &menu), UI_ACCESS_OK, "hidden menu");
    uia_custom_desc(&da, menu, w, g, 913, UI_STATE_FOCUSED);
    TEST_ASSERT_EQ(ui_access_upsert_node(&da, &id_a), UI_ACCESS_OK, "focused item of a hidden menu");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), uia_ctrl_node(w, tb), "textbox has focus");
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), uia_ctrl_node(w, tb), "a rebuild agrees");

    /* A node described before a move lands where the moved window puts it. */
    uia_custom_desc(&da, ui_access_find_window_node(w, g), w, g, 914, 0);
    ui_access_test_set_upsert_hook(uia_hook_move);
    TEST_ASSERT_EQ(ui_access_upsert_node(&da, &id_a), UI_ACCESS_OK, "upsert across a move");
    TEST_ASSERT_EQ(ui_access_get_node(id_a, &n), UI_ACCESS_OK, "get moved node");
    TEST_ASSERT_EQ(n.x, da.x + 50, "node follows the window across");
    TEST_ASSERT_EQ(n.y, da.y + 30, "node follows the window down");

    /* One described before a resize is held back until it is described again. */
    ui_access_test_set_upsert_hook(uia_hook_resize);
    TEST_ASSERT_EQ(ui_access_upsert_node(&da, &id_a), UI_ACCESS_OK, "upsert across a resize");
    TEST_ASSERT_EQ(ui_access_get_node(id_a, &n), UI_ACCESS_OK, "get stale node");
    TEST_ASSERT((n.states & UI_STATE_VISIBLE) == 0u, "pre-resize geometry is not shown");
    TEST_ASSERT_EQ(ui_access_upsert_node(&da, &id_a), UI_ACCESS_OK, "describe it again");
    TEST_ASSERT_EQ(ui_access_get_node(id_a, &n), UI_ACCESS_OK, "get fresh node");
    TEST_ASSERT((n.states & UI_STATE_VISIBLE) != 0u, "the new description is shown");
    uia_test_teardown();
}

static void test_uia_hover_ends_when_the_mouse_goes_to_another_window(void)
{
    int a, b, btn, bar;
    uint32_t i;
    ui_node_id_t id = UI_NODE_ID_NONE;
    ui_node_t n;

    uia_test_setup();
    a = wm_test_create_window_ex("Hovered", 10, 10, 200, 120, WM_DEFAULT_FLAGS);
    b = wm_test_create_window_ex("Pressed", 300, 10, 200, 120, WM_DEFAULT_FLAGS);
    btn = ctrl_create_button(a, 10, 10, 80, 24, "Go", (ctrl_click_fn)0);
    for (i = 0u; i < 2u; i++) {
        (void)ctrl_handle_mouse(a, 20, 20, 0u);
        ui_access_rebuild_window(a);
        id = uia_ctrl_node(a, btn);
        TEST_ASSERT_EQ(ui_access_get_node(id, &n), UI_ACCESS_OK, "get hovered button");
        TEST_ASSERT((n.states & UI_STATE_HOVERED) != 0u, "button is under the pointer");
        /* Window B holds no controls, and the mouse reaches it with a press. */
        (void)ctrl_handle_mouse(b, 5, 5, 1u);
        (void)ctrl_handle_mouse(b, 5, 5, 0u);
        if (i == 0u)
            ui_access_rebuild_window(a);
        else
            ui_access_rebuild_tree();
        TEST_ASSERT_EQ(ui_access_get_node(id, &n), UI_ACCESS_OK, "get button again");
        TEST_ASSERT((n.states & UI_STATE_HOVERED) == 0u, "hover ended with the pointer elsewhere");
    }

    /* A press on another window's title bar reaches no controls at all. */
    wm_focus_window(a);
    wm_handle_mouse_at(10 + (int32_t)WM_BORDER_WIDTH + 20, 10 + (int32_t)WM_TITLEBAR_HEIGHT + 20, 0u, 0ULL);
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(id, &n), UI_ACCESS_OK, "get button under the pointer");
    TEST_ASSERT((n.states & UI_STATE_HOVERED) != 0u, "hover through the window manager");
    wm_handle_mouse_at(350, 18, 1u, 0ULL);
    wm_handle_mouse_at(350, 18, 0u, 0ULL);
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(id, &n), UI_ACCESS_OK, "get button after the title bar");
    TEST_ASSERT((n.states & UI_STATE_HOVERED) == 0u, "a title bar press ends the hover");

    /* A scrollbar drag released over the button leaves the pointer on the button. */
    bar = ctrl_create_scrollbar(a, 120, 10, 16, 80, CTRL_SCROLLBAR_VERT, 100u, 20u);
    TEST_ASSERT(bar >= 0, "create scrollbar");
    (void)ctrl_handle_mouse(a, 126, 14, 0u);
    (void)ctrl_handle_mouse(a, 126, 14, 1u);
    (void)ctrl_handle_mouse(a, 20, 20, 1u);
    TEST_ASSERT_EQ(ctrl_handle_mouse(a, 20, 20, 0u), 1, "the release ends the drag");
    ui_access_flush_dirty_quiet();
    TEST_ASSERT_EQ(ui_access_get_node(uia_ctrl_node(a, bar), &n), UI_ACCESS_OK, "get scrollbar");
    TEST_ASSERT((n.states & UI_STATE_HOVERED) == 0u, "scrollbar is no longer under the pointer");
    TEST_ASSERT_EQ(ui_access_get_node(uia_ctrl_node(a, btn), &n), UI_ACCESS_OK, "get drop target");
    TEST_ASSERT((n.states & UI_STATE_HOVERED) != 0u, "the button is");
    uia_test_teardown();
}

void test_register_ui_access(void)
{
    test_suite_register_cat("UI Access: tree rebuild and stable IDs",
                            test_uia_tree_rebuild_and_stable_ids, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: handle reuse retires stale IDs",
                            test_uia_handle_reuse_retires_stale_ids, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: focus minimize dialog and actions",
                            test_uia_focus_minimize_dialog_and_actions, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: textbox name stable across edits",
                            test_uia_textbox_name_stable_across_value_edits, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: text surface provider and lifecycle",
                            test_uia_text_surface_provider_and_lifecycle, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: custom subtrees churn and rollback",
                            test_uia_custom_subtrees_churn_and_rollback, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: window metadata and atomic focus rev",
                            test_uia_window_metadata_and_atomic_focus_rev, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: production terminal and dirty sync",
                            test_uia_production_terminal_and_dirty_sync, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: provider replacement and final removal",
                            test_uia_provider_replacement_is_whole_and_removal_final, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: refresh order and drains",
                            test_uia_refresh_order_and_drains, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: focus fallback and declared focus",
                            test_uia_focus_fallback_and_declared_focus, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: a waiting replacement yields to a closing window",
                            test_uia_waiting_replacement_yields_to_window_close, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: late input and late publication lose",
                            test_uia_late_input_and_publication_lose, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: hover ends when the mouse goes to another window",
                            test_uia_hover_ends_when_the_mouse_goes_to_another_window, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: inventory ids are kept whole",
                            test_uia_inventory_ids_are_kept_whole, TEST_CAT_DESKTOP);
}

#endif /* KERNEL_TESTS */
