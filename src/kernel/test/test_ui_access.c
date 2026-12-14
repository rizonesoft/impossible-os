/* ============================================================================
 * test_ui_access.c -- Unit tests for TODO-07 s1 (UI Accessibility Semantic Tree)
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "ui_access.h"
#include "desktop/controls.h"
#include "desktop/wm.h"
#include "libc/string.h"
#include "kernel/test/test.h"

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

    /* Switch WM focus to w2, then refresh ONLY former foreground window w1 -> w2 MUST own focus */
    wm_test_set_focused(w2);
    ui_access_rebuild_window(w1);
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_id,
                   "refreshing former foreground w1 reconciles focus onto w2");
    if (ui_access_get_node(w2_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & (UI_STATE_ACTIVE | UI_STATE_FOCUSED)) ==
                    (UI_STATE_ACTIVE | UI_STATE_FOCUSED), "w2 active and focused");
    } else {
        TEST_ASSERT(0, "get w2 after w1 refresh");
    }
    if (ui_access_get_node(tb1_id, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "tb1 lost focus");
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

    uia_test_teardown();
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
    if (st->self_unregister) {
        st->self_unregister = 0;
        ui_access_unregister_text_provider(window_handle, window_gen);
        return 0;
    }
    if (st->self_replace) {
        st->self_replace = 0;
        (void)ui_access_register_text_provider(window_handle, window_gen,
                                               mock_term_provider, st->replace_ctx);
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
    mock_term_state_t ts1 = { "C:\\> dir", 0u, 8u, 0, 0, 0, 0, (void *)0, 0u };
    mock_term_state_t ts1_new = { "Replaced", 0u, 8u, 0, 0, 0, 0, (void *)0, 0u };
    mock_term_state_t ts2 = { "Other", 0u, 5u, 0, 0, 0, 0, (void *)0, 0u };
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
    TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1, mock_term_provider, &ts1),
                   UI_ACCESS_OK, "register text provider 1");
    TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2, mock_term_provider, &ts2),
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
    ts1.should_fail = 0;
    ui_access_rebuild_window(w1);
    if (ui_access_get_node(surf1, &node) == UI_ACCESS_OK) {
        TEST_ASSERT((node.states & UI_STATE_UNAVAILABLE) == 0u, "recovered from unavailable");
        TEST_ASSERT((node.states & UI_STATE_VISIBLE) != 0u, "visible again");
    } else {
        TEST_ASSERT(0, "get recovered text surface");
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
    TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1, mock_term_provider, &ts1),
                   UI_ACCESS_OK, "re-register provider");
    ui_access_rebuild_window(w1);
    surf_reopen = ui_access_find_text_surface_node(w1, g1);
    TEST_ASSERT(surf_reopen != UI_NODE_ID_NONE && surf_reopen != surf1 && surf_reopen != surf_rep,
                "re-registered surface has fresh ID (no resurrection)");

    ui_access_unregister_text_provider(w1, g1);
    ui_access_unregister_text_provider(w2, g2);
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

    /* ID-map churn (>2100 ephemeral custom nodes), then retain a post-churn node and upsert it twice */
    for (i = 0; i < 2100u; i++) {
        ui_node_id_t tmp_id = 0;
        memset(&d, 0, sizeof(d));
        d.parent_id = UI_NODE_ID_ROOT;
        d.owner_kind = UI_OWNER_CUSTOM;
        d.window_handle = -1;
        d.item_id = (int32_t)(1000u + i);
        d.item_gen = 1u;
        d.role = UI_ROLE_LIST_ITEM;
        d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
        d.name = "Ephemeral";
        if (ui_access_upsert_node(&d, &tmp_id) == UI_ACCESS_OK)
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

    /* Pool-exhaustion rollback: fill pool to UI_ACCESS_MAX_NODES, add another window,
     * verify rebuild aborts cleanly preserving rev/focus/count, then free 1 node and retry. */
    {
        ui_node_id_t first_filler = 0;
        uint32_t rev_before;
        uint32_t cnt_before;
        ui_node_id_t foc_before;
        int w_extra;

        for (i = 0; ui_access_get_node_count() < UI_ACCESS_MAX_NODES && i < UI_ACCESS_MAX_NODES; i++) {
            ui_node_id_t fid = 0;
            memset(&d, 0, sizeof(d));
            d.parent_id = UI_NODE_ID_ROOT;
            d.owner_kind = UI_OWNER_CUSTOM;
            d.window_handle = -1;
            d.item_id = (int32_t)(50000u + i);
            d.item_gen = 1u;
            d.role = UI_ROLE_LIST_ITEM;
            d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
            d.name = "Filler";
            if (ui_access_upsert_node(&d, &fid) == UI_ACCESS_OK && first_filler == 0)
                first_filler = fid;
        }
        TEST_ASSERT_EQ(ui_access_get_node_count(), UI_ACCESS_MAX_NODES, "pool filled to capacity");

        rev_before = ui_access_get_tree_revision();
        cnt_before = ui_access_get_node_count();
        foc_before = ui_access_get_focused_node_id();
        w_extra = wm_test_create_window_ex("Overflow", 80, 80, 120, 90, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_extra >= 0, "create overflow window");

        /* Rebuild must abort cleanly and preserve rev, count, and focus */
        TEST_ASSERT_EQ(ui_access_rebuild_tree(), cnt_before, "exhausted rebuild kept prior node count");
        TEST_ASSERT_EQ(ui_access_get_tree_revision(), rev_before, "exhausted rebuild kept prior rev");
        TEST_ASSERT_EQ(ui_access_get_focused_node_id(), foc_before, "exhausted rebuild kept prior focus");

        /* Free one filler node -> subsequent rebuild succeeds and publishes w_extra */
        TEST_ASSERT_EQ(ui_access_remove_subtree(first_filler), UI_ACCESS_OK, "free one filler");
        (void)ui_access_rebuild_tree();
        TEST_ASSERT(ui_access_get_tree_revision() > rev_before, "retry rebuild succeeded");
        TEST_ASSERT(ui_access_find_window_node(w_extra, wm_get_window_generation(w_extra)) != UI_NODE_ID_NONE,
                    "overflow window published after freeing slot");
    }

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
}

#endif /* KERNEL_TESTS */
