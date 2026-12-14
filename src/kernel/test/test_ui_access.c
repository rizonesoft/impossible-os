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

/* 1. Tree rebuild, roles, states, values, actions, bounds, inventory_id, stable IDs */
static void test_uia_tree_rebuild_and_stable_ids(void)
{
    int wh;
    uint32_t wgen;
    int btn, lbl, tb, sb;
    uint32_t btn_gen, tb_gen;
    uint32_t n1, n2;
    ui_node_id_t win_id, btn_id, tb_id;
    ui_node_t wnode, bnode, tnode;
    char name_buf[64];

    uia_test_setup();

    wh = wm_test_create_window_ex("Gallery", 100, 80, 400, 300, WM_DEFAULT_FLAGS);
    TEST_ASSERT(wh >= 0, "create window");
    wgen = wm_get_window_generation(wh);
    TEST_ASSERT(wgen != 0u, "window generation non-zero");

    btn = ctrl_create_button(wh, 10, 20, 90, 28, "Apply", (ctrl_click_fn)0);
    lbl = ctrl_create_label(wh, 10, 60, 120, 20, "Status:", CTRL_COLOR_TEXT);
    tb  = ctrl_create_textbox(wh, 10, 90, 180, 26);
    sb  = ctrl_create_scrollbar(wh, 360, 10, 16, 200, CTRL_SCROLLBAR_VERT, 100, 25);
    TEST_ASSERT(btn >= 0 && lbl >= 0 && tb >= 0 && sb >= 0, "create 4 controls");

    TEST_ASSERT_EQ(ctrl_set_inventory_id(wh, btn, "gallery.apply_btn"), 0, "set btn inventory_id");
    TEST_ASSERT_EQ(ctrl_set_description(wh, btn, "Apply current settings"), 0, "set btn desc");
    TEST_ASSERT_EQ(ctrl_set_accessible_name(wh, tb, "Filter Query"), 0, "set tb name");
    TEST_ASSERT_EQ(ctrl_set_inventory_id(wh, tb, "gallery.filter_input"), 0, "set tb inventory_id");

    /* Upgrade of TODO-05 s8: provider-backed role & name helpers */
    TEST_ASSERT_EQ(ctrl_get_accessible_role(wh, btn), (int)UI_ROLE_BUTTON, "btn role");
    TEST_ASSERT_EQ(ctrl_get_accessible_role(wh, tb), (int)UI_ROLE_TEXTBOX, "tb role");
    TEST_ASSERT(ctrl_get_accessible_name(wh, btn, name_buf, sizeof(name_buf)) > 0, "btn name");
    TEST_ASSERT_EQ(strcmp(name_buf, "Apply"), 0, "btn name matches");

    n1 = ui_access_rebuild_tree();
    TEST_ASSERT(n1 >= 6u, "root + window + 4 controls");

    win_id = ui_access_find_window_node(wh, wgen);
    btn_gen = ctrl_get_generation(wh, btn);
    tb_gen = ctrl_get_generation(wh, tb);
    btn_id = ui_access_find_control_node(wh, wgen, btn, btn_gen);
    tb_id  = ui_access_find_control_node(wh, wgen, tb, tb_gen);
    TEST_ASSERT(win_id != UI_NODE_ID_NONE, "window node found");
    TEST_ASSERT(btn_id != UI_NODE_ID_NONE, "button node found");
    TEST_ASSERT(tb_id != UI_NODE_ID_NONE, "textbox node found");

    TEST_ASSERT_EQ(ui_access_get_node(win_id, &wnode), UI_ACCESS_OK, "get window node");
    TEST_ASSERT_EQ(wnode.role, UI_ROLE_WINDOW, "window role");
    TEST_ASSERT_EQ(wnode.parent_id, UI_NODE_ID_ROOT, "window parent is root");
    TEST_ASSERT_EQ(wnode.child_count, 4u, "window has 4 children");

    TEST_ASSERT_EQ(ui_access_get_node(btn_id, &bnode), UI_ACCESS_OK, "get button node");
    TEST_ASSERT_EQ(bnode.role, UI_ROLE_BUTTON, "button role");
    TEST_ASSERT_EQ(bnode.parent_id, win_id, "button parent is window");
    TEST_ASSERT_EQ(bnode.sibling_index, 0u, "button sibling index 0");
    TEST_ASSERT((bnode.states & (UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE)) ==
                (UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_FOCUSABLE), "button states");
    TEST_ASSERT((bnode.actions & (UI_ACTION_PRESS | UI_ACTION_FOCUS)) ==
                (UI_ACTION_PRESS | UI_ACTION_FOCUS), "button actions");
    TEST_ASSERT_EQ(strcmp(bnode.name, "Apply"), 0, "button node name");
    TEST_ASSERT_EQ(strcmp(bnode.description, "Apply current settings"), 0, "button node desc");
    TEST_ASSERT(bnode.inventory_id != (const char *)0 &&
                strcmp(bnode.inventory_id, "gallery.apply_btn") == 0, "button inventory_id");
    TEST_ASSERT_EQ(bnode.x, 100 + (int32_t)WM_BORDER_WIDTH + 10, "button screen x");
    TEST_ASSERT_EQ(bnode.y, 80 + (int32_t)WM_TITLEBAR_HEIGHT + 20, "button screen y");
    TEST_ASSERT_EQ(bnode.tab_index, 0, "button tab_index 0");

    TEST_ASSERT_EQ(ui_access_get_node(tb_id, &tnode), UI_ACCESS_OK, "get textbox node");
    TEST_ASSERT_EQ(tnode.sibling_index, 2u, "textbox sibling index 2");
    TEST_ASSERT_EQ(tnode.tab_index, 1, "textbox tab_index 1 (label skipped)");

    /* Rebuild preserves exact stable node IDs */
    n2 = ui_access_rebuild_tree();
    TEST_ASSERT_EQ(n2, n1, "rebuild node count stable");
    TEST_ASSERT_EQ(ui_access_find_window_node(wh, wgen), win_id, "window ID stable");
    TEST_ASSERT_EQ(ui_access_find_control_node(wh, wgen, btn, btn_gen), btn_id, "btn ID stable");
    TEST_ASSERT_EQ(ui_access_find_control_node(wh, wgen, tb, tb_gen), tb_id, "tb ID stable");

    uia_test_teardown();
}

/* 2. Reused WM handle retires stale IDs and never inherits old controls */
static void test_uia_handle_reuse_retires_stale_ids(void)
{
    int wh1, wh2;
    uint32_t gen1, gen2;
    int btn1;
    uint32_t btn1_gen;
    ui_node_id_t win1_id, btn1_id, win2_id;
    ui_node_t tmp;

    uia_test_setup();

    wh1 = wm_test_create_window_ex("First", 20, 20, 240, 160, WM_DEFAULT_FLAGS);
    TEST_ASSERT(wh1 >= 0, "create first window");
    gen1 = wm_get_window_generation(wh1);
    btn1 = ctrl_create_button(wh1, 8, 8, 80, 24, "Old", (ctrl_click_fn)0);
    TEST_ASSERT(btn1 >= 0, "create old button");
    btn1_gen = ctrl_get_generation(wh1, btn1);

    ui_access_rebuild_tree();
    win1_id = ui_access_find_window_node(wh1, gen1);
    btn1_id = ui_access_find_control_node(wh1, gen1, btn1, btn1_gen);
    TEST_ASSERT(win1_id != UI_NODE_ID_NONE && btn1_id != UI_NODE_ID_NONE, "initial IDs valid");

    /* Destroy first window (without explicitly calling ctrl_destroy_all) and reuse slot */
    wm_destroy_window(wh1);
    wh2 = wm_test_create_window_ex("Second", 40, 40, 240, 160, WM_DEFAULT_FLAGS);
    TEST_ASSERT_EQ(wh2, wh1, "WM reused lowest free handle slot");
    gen2 = wm_get_window_generation(wh2);
    TEST_ASSERT(gen2 != gen1, "WM generation advanced on reuse");

    ui_access_rebuild_tree();
    win2_id = ui_access_find_window_node(wh2, gen2);
    TEST_ASSERT(win2_id != UI_NODE_ID_NONE && win2_id != win1_id, "new window got fresh node ID");

    /* Old IDs MUST return UI_ACCESS_ERR_STALE_HANDLE, never resolve to new window/controls */
    TEST_ASSERT_EQ(ui_access_get_node(win1_id, &tmp), UI_ACCESS_ERR_STALE_HANDLE, "stale window ID");
    TEST_ASSERT_EQ(ui_access_get_node(btn1_id, &tmp), UI_ACCESS_ERR_STALE_HANDLE, "stale control ID");
    TEST_ASSERT_EQ(ui_access_get_node(999999u, &tmp), UI_ACCESS_ERR_NOT_FOUND, "unknown ID");
    TEST_ASSERT_EQ(ui_access_get_node(UI_NODE_ID_NONE, &tmp), UI_ACCESS_ERR_INVALID, "zero ID");

    /* New window must NOT inherit old controls */
    TEST_ASSERT_EQ(ui_access_get_node(win2_id, &tmp), UI_ACCESS_OK, "get new window");
    TEST_ASSERT_EQ(tmp.child_count, 0u, "reused window slot has 0 inherited controls");

    uia_test_teardown();
}

/* 3. Focus reconciliation across windows, minimize, and restore */
static void test_uia_focus_reconciliation_across_windows(void)
{
    int w1, w2;
    uint32_t g1, g2;
    int tb1;
    uint32_t tb1_gen;
    ui_node_id_t tb1_id, w2_id;
    ui_node_t node;

    uia_test_setup();

    w1 = wm_test_create_window_ex("Gallery", 10, 10, 300, 200, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("Cmd", 60, 60, 300, 200, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w1 >= 0 && w2 >= 0, "create two windows");
    g1 = wm_get_window_generation(w1);
    g2 = wm_get_window_generation(w2);

    tb1 = ctrl_create_textbox(w1, 10, 10, 160, 24);
    TEST_ASSERT(tb1 >= 0, "create textbox in w1");
    tb1_gen = ctrl_get_generation(w1, tb1);
    ctrl_set_accessible_name(w1, tb1, "Gallery Input");
    ctrl_set_focus(w1, tb1);

    /* Focus w1 -> tb1 is semantically focused */
    wm_test_set_focused(w1);
    ui_access_rebuild_tree();
    tb1_id = ui_access_find_control_node(w1, g1, tb1, tb1_gen);
    w2_id  = ui_access_find_window_node(w2, g2);
    TEST_ASSERT_EQ(ui_access_get_node(tb1_id, &node), UI_ACCESS_OK, "get tb1");
    TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "tb1 focused while w1 active");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), tb1_id, "focused node is tb1");

    /* Switch WM focus to w2 -> background tb1 MUST lose semantic focus */
    wm_test_set_focused(w2);
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_node(tb1_id, &node), UI_ACCESS_OK, "get tb1 after switch");
    TEST_ASSERT((node.states & UI_STATE_FOCUSED) == 0u, "background tb1 not focused");
    TEST_ASSERT_EQ(ui_access_get_focused_node_id(), w2_id, "focused node is w2");

    /* Return focus to w1 -> tb1 regains semantic focus */
    wm_test_set_focused(w1);
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_node(tb1_id, &node), UI_ACCESS_OK, "get tb1 after restore");
    TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "tb1 focused again on w1 restore");

    /* Destroy w1 -> tb1 becomes stale and is no longer focused */
    wm_destroy_window(w1);
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_get_node(tb1_id, &node), UI_ACCESS_ERR_STALE_HANDLE, "destroyed tb1 stale");
    TEST_ASSERT(ui_access_get_focused_node_id() != tb1_id, "destroyed tb1 not focused");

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

    wh = wm_test_create_window_ex("Form", 10, 10, 300, 180, WM_DEFAULT_FLAGS);
    wgen = wm_get_window_generation(wh);
    tb = ctrl_create_textbox(wh, 12, 12, 200, 26);
    tb_gen = ctrl_get_generation(wh, tb);
    ctrl_set_accessible_name(wh, tb, "Username");
    ctrl_set_focus(wh, tb);
    wm_test_set_focused(wh);

    ui_access_rebuild_tree();
    tb_id = ui_access_find_control_node(wh, wgen, tb, tb_gen);
    TEST_ASSERT_EQ(ui_access_get_node(tb_id, &node), UI_ACCESS_OK, "get empty textbox");
    TEST_ASSERT_EQ(strcmp(node.name, "Username"), 0, "name set when empty");
    TEST_ASSERT_EQ(strcmp(node.value.text, ""), 0, "value initially empty");

    /* Type into textbox and rebuild */
    ctrl_handle_key(wh, 'a');
    ctrl_handle_key(wh, 'b');
    ctrl_handle_key(wh, 'c');
    ui_access_rebuild_tree();

    TEST_ASSERT_EQ(ui_access_get_node(tb_id, &node), UI_ACCESS_OK, "get edited textbox");
    TEST_ASSERT_EQ(strcmp(node.name, "Username"), 0, "name unchanged after typing");
    TEST_ASSERT_EQ(strcmp(node.value.text, "abc"), 0, "value updated");
    TEST_ASSERT_EQ(node.value.caret_pos, 3u, "caret position tracked");

    uia_test_teardown();
}

/* 5. Text-surface provider (Command Prompt contract): snapshot, rebuild, close/reopen */
typedef struct {
    const char *text;
    uint32_t    caret_row;
    uint32_t    caret_col;
} mock_term_state_t;

static int mock_term_provider(int32_t window_handle, uint32_t window_gen,
                              ui_text_surface_snapshot_t *out, void *ctx)
{
    const mock_term_state_t *st = (const mock_term_state_t *)ctx;
    uint32_t i = 0;

    (void)window_handle;
    (void)window_gen;
    if (!out || !st)
        return -1;
    memset(out, 0, sizeof(*out));
    memcpy(out->name, "Command Prompt", 15);
    out->inventory_id = "shell.cmd.text_surface";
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
    mock_term_state_t ts = { "C:\\> dir", 0u, 8u };
    ui_node_id_t surf1, surf2;
    ui_node_t node;

    uia_test_setup();

    w1 = wm_test_create_window_ex("Command Prompt", 50, 50, 640, 400, WM_DEFAULT_FLAGS);
    g1 = wm_get_window_generation(w1);
    wm_test_set_focused(w1);
    TEST_ASSERT_EQ(ui_access_register_text_provider(w1, g1, mock_term_provider, &ts),
                   UI_ACCESS_OK, "register text provider");

    ui_access_rebuild_tree();
    surf1 = ui_access_find_text_surface_node(w1, g1);
    TEST_ASSERT(surf1 != UI_NODE_ID_NONE, "text surface node created");
    TEST_ASSERT_EQ(ui_access_get_node(surf1, &node), UI_ACCESS_OK, "get text surface");
    TEST_ASSERT_EQ(node.role, UI_ROLE_TEXT_SURFACE, "role is text_surface");
    TEST_ASSERT_EQ(strcmp(node.value.text, "C:\\> dir"), 0, "surface text matches");
    TEST_ASSERT_EQ(node.value.caret_col, 8u, "cursor col matches");
    TEST_ASSERT((node.states & UI_STATE_FOCUSED) != 0u, "focused when cmd window focused");

    /* Update text/scroll and rebuild -> ID stays stable */
    ts.text = "C:\\> ver\nImpossible OS";
    ts.caret_row = 1u;
    ts.caret_col = 13u;
    ui_access_rebuild_tree();
    TEST_ASSERT_EQ(ui_access_find_text_surface_node(w1, g1), surf1, "surface ID stable on scroll");
    TEST_ASSERT_EQ(ui_access_get_node(surf1, &node), UI_ACCESS_OK, "get updated surface");
    TEST_ASSERT_EQ(node.value.caret_row, 1u, "cursor row updated");

    /* Close and reopen -> old surface ID is stale, new surface gets fresh ID */
    ui_access_unregister_text_provider(w1, g1);
    wm_destroy_window(w1);
    w2 = wm_test_create_window_ex("Command Prompt", 50, 50, 640, 400, WM_DEFAULT_FLAGS);
    g2 = wm_get_window_generation(w2);
    TEST_ASSERT_EQ(ui_access_register_text_provider(w2, g2, mock_term_provider, &ts),
                   UI_ACCESS_OK, "register reopened provider");
    ui_access_rebuild_tree();
    surf2 = ui_access_find_text_surface_node(w2, g2);
    TEST_ASSERT(surf2 != UI_NODE_ID_NONE && surf2 != surf1, "reopened surface has new ID");
    TEST_ASSERT_EQ(ui_access_get_node(surf1, &node), UI_ACCESS_ERR_STALE_HANDLE, "old surface stale");

    uia_test_teardown();
}

/* 6. Custom subtrees (menu, list, tree), cycle rejection, and subtree removal */
static void test_uia_custom_subtrees_and_cycle_guard(void)
{
    ui_node_desc_t d;
    ui_node_id_t menu_id = 0, item1 = 0, item2 = 0;
    ui_node_id_t kids[4];
    uint32_t kcount = 0;
    ui_node_t node;

    uia_test_setup();

    memset(&d, 0, sizeof(d));
    d.parent_id = UI_NODE_ID_ROOT;
    d.owner_kind = UI_OWNER_CUSTOM;
    d.window_handle = -1;
    d.item_id = 1;
    d.item_gen = 1;
    d.role = UI_ROLE_MENU;
    d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_EXPANDED;
    d.actions = UI_ACTION_COLLAPSE;
    d.name = "File Menu";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &menu_id), UI_ACCESS_OK, "upsert menu");

    d.parent_id = menu_id;
    d.item_id = 2;
    d.role = UI_ROLE_MENU_ITEM;
    d.states = UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_SELECTED;
    d.actions = UI_ACTION_PRESS | UI_ACTION_SELECT;
    d.name = "Open";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item1), UI_ACCESS_OK, "upsert item1");

    d.item_id = 3;
    d.name = "Exit";
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, &item2), UI_ACCESS_OK, "upsert item2");

    TEST_ASSERT_EQ(ui_access_get_children_ids(menu_id, kids, 4, &kcount), UI_ACCESS_OK, "get kids");
    TEST_ASSERT_EQ(kcount, 2u, "menu has 2 items");
    TEST_ASSERT_EQ(kids[0], item1, "first child is item1");
    TEST_ASSERT_EQ(kids[1], item2, "second child is item2");

    /* Attempt to reparent menu under its own child item1 -> cycle rejected */
    d.parent_id = item1;
    d.item_id = 1;
    d.role = UI_ROLE_MENU;
    TEST_ASSERT_EQ(ui_access_upsert_node(&d, (ui_node_id_t *)0), UI_ACCESS_ERR_CYCLE, "cycle rejected");

    /* Remove menu subtree -> both menu and items become stale */
    TEST_ASSERT_EQ(ui_access_remove_subtree(menu_id), UI_ACCESS_OK, "remove menu subtree");
    TEST_ASSERT_EQ(ui_access_get_node(menu_id, &node), UI_ACCESS_ERR_STALE_HANDLE, "menu stale");
    TEST_ASSERT_EQ(ui_access_get_node(item1, &node), UI_ACCESS_ERR_STALE_HANDLE, "item1 stale");
    TEST_ASSERT_EQ(ui_access_get_node(item2, &node), UI_ACCESS_ERR_STALE_HANDLE, "item2 stale");

    uia_test_teardown();
}

void test_register_ui_access(void)
{
    test_suite_register_cat("UI Access: tree rebuild and stable IDs",
                            test_uia_tree_rebuild_and_stable_ids, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: handle reuse retires stale IDs",
                            test_uia_handle_reuse_retires_stale_ids, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: focus reconciliation across windows",
                            test_uia_focus_reconciliation_across_windows, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: textbox name stable across edits",
                            test_uia_textbox_name_stable_across_value_edits, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: text surface provider lifecycle",
                            test_uia_text_surface_provider_and_lifecycle, TEST_CAT_DESKTOP);
    test_suite_register_cat("UI Access: custom subtrees and cycle guard",
                            test_uia_custom_subtrees_and_cycle_guard, TEST_CAT_DESKTOP);
}

#endif /* KERNEL_TESTS */
