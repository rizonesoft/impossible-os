/* ============================================================================
 * terminal.c -- Graphical Command Prompt window
 *
 * Kernel-side terminal that renders cmd.exe text output into a WM window and
 * provides a keyboard input ring buffer for sys_read consumption.
 *
 * The text buffer is a grid of (TERM_ROWS × TERM_COLS) characters.  Writing
 * past the last column wraps, writing past the last row scrolls up.  The
 * terminal renders via font_get_glyph() + wm_put_pixel() into the WM
 * window's client-area framebuffer.
 * ============================================================================ */

#include "desktop/terminal.h"
#include "desktop/wm.h"
#include "desktop/font.h"
#include "ui_access.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/klog.h"
#include "kernel/main/shell_loader.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"

/* ---- Internal state ---- */

/* Text buffer (backing grid supports expanded viewports up to 160x60 while
 * preserving rightmost columns when temporarily narrowed on 640px maximize).
 * term_grid_lock serializes viewport transitions with cursor and grid edits. */
#define TERM_MAX_COLS 160
#define TERM_MAX_ROWS 60
static spinlock_t term_grid_lock = SPINLOCK_INIT;
static char       term_cells[TERM_MAX_ROWS][TERM_MAX_COLS];
static char       term_render_snap[TERM_MAX_ROWS][TERM_MAX_COLS];
static uint8_t    term_row_wrapped[TERM_MAX_ROWS];
static uint8_t    term_row_wrap_col[TERM_MAX_ROWS];
static uint8_t    term_row_line_cols[TERM_MAX_ROWS];
static int        term_view_cols = TERM_COLS;
static int        term_view_rows = TERM_ROWS;
static int        term_view_col_off = 0;
static uint32_t   term_client_w;
static uint32_t   term_client_h;
static int        cursor_row;
static int        cursor_col;

/* Return the visible backing column the cursor occupies: when pending wrap at
 * the logical row boundary (cursor_col >= eff_cols), the cursor sits on the
 * last occupied column (eff_cols - 1) rather than scrolling an un-narrowed
 * viewport right by 1 and hiding column 0. Caller MUST hold term_grid_lock. */
static int term_effective_cursor_col_locked(int cols)
{
    int eff_cols = cols;
    int cur = cursor_col;
    if (eff_cols < 1)
        eff_cols = 1;
    if (eff_cols > TERM_MAX_COLS)
        eff_cols = TERM_MAX_COLS;
    if (cursor_row >= 0 && cursor_row < TERM_MAX_ROWS &&
        (int)term_row_line_cols[cursor_row] > eff_cols)
        eff_cols = (int)term_row_line_cols[cursor_row];
    if (eff_cols > TERM_MAX_COLS)
        eff_cols = TERM_MAX_COLS;
    if (cur >= eff_cols && cur > 0)
        cur = eff_cols - 1;
    if (cur < 0)
        cur = 0;
    return cur;
}

/* Keep the effective cursor column visible inside
 * [term_view_col_off, term_view_col_off + cols) so narrowed-viewport edits
 * stay visible before widening while exact-width rows keep col 0 anchored.
 * Caller MUST hold term_grid_lock. */
static void term_sync_view_col_off_locked(int cols)
{
    int cur;
    if (cols < 1)
        cols = 1;
    if (cols > TERM_MAX_COLS)
        cols = TERM_MAX_COLS;
    cur = term_effective_cursor_col_locked(cols);
    if (cur < cols) {
        term_view_col_off = 0;
    } else if (cur < term_view_col_off) {
        term_view_col_off = cur;
    } else if (cur >= term_view_col_off + cols) {
        term_view_col_off = cur - cols + 1;
    }
    if (term_view_col_off + cols > TERM_MAX_COLS)
        term_view_col_off = TERM_MAX_COLS - cols;
    if (term_view_col_off < 0)
        term_view_col_off = 0;
}

/* Input ring buffer (keyboard → sys_read) */
static char     input_ring[TERM_INPUT_BUF];
static int      ring_head;   /* next write position */
static int      ring_tail;   /* next read position */
/* Guards head/tail/ring: written from interrupt context (PS/2 IRQ + USB HID
 * tick-ISR poller both route here via terminal_key_input), drained from the
 * shell thread; irqsave so an SMP read cannot race a keyboard ISR push. */
static spinlock_t term_input_lock = SPINLOCK_INIT;

/* Window handle + generation (prevents reused slots from matching terminal) */
static int          term_handle = -1;
static uint32_t     term_window_gen = 0;
static volatile int term_dirty;    /* 1 = needs glyph repaint */
static volatile int term_bg_dirty; /* 1 = full TERM_BG clear needed (open/resize) */

/* Console session + shell task ownership (separated from WM window lifetime so
 * closing the window clears term_handle/term_window_gen immediately without
 * detaching a live shell's console I/O or spawning competing shell readers). */
static int          term_session_active = 0;
static uint32_t     term_input_session_gen = 1u;
static spinlock_t   term_shell_lock = SPINLOCK_INIT;
static uint32_t     term_shell_pid = 0;
static uint8_t      term_shell_launching = 0;
static uint8_t      term_shell_failed = 0;
static uint8_t      term_no_shell_notified = 0;
static uint8_t      term_open_failed = 0;

#ifdef KERNEL_TESTS
static int  (*term_test_spawn_fn)(void) = (int (*)(void))0;
static int  (*term_test_is_alive_fn)(uint32_t pid) = (int (*)(uint32_t))0;
static void (*term_test_cleanup_fn)(uint32_t pid) = (void (*)(uint32_t))0;
static int  (*term_test_create_window_fn)(void) = (int (*)(void))0;
#endif

/* ---- Colors ---- */
#define TERM_BG   0xFF0C0C0C   /* Win11 Command Prompt black    */
#define TERM_FG   0xFFCCCCCC   /* light gray text */
#define TERM_PROMPT_FG 0xFF60CDFF  /* Win11 accent blue prompt */

/* ---- Padding (inner margin like Windows Command Prompt) ---- */
#define TERM_PAD_X  8   /* left/right padding in pixels */
#define TERM_PAD_Y  4   /* top/bottom padding in pixels */

/* ---- Pixel dimensions ---- */
#define TERM_PX_WIDTH  (TERM_COLS * FONT_WIDTH  + TERM_PAD_X * 2)
#define TERM_PX_HEIGHT (TERM_ROWS * FONT_HEIGHT + TERM_PAD_Y * 2)

/* ---- Helpers ---- */

static void term_memset(void *dst, int val, uint64_t n)
{
    uint8_t *d = (uint8_t *)dst;
    uint64_t i;
    for (i = 0; i < n; i++)
        d[i] = (uint8_t)val;
}

static void term_memcpy(void *dst, const void *src, uint64_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint64_t i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* Scroll `rows` active viewport rows up by one row (caller holds term_grid_lock). */
static void scroll_up_locked(int rows)
{
    int r;
    if (rows < 1) rows = 1;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    for (r = 0; r < rows - 1; r++) {
        term_memcpy(term_cells[r], term_cells[r + 1], TERM_MAX_COLS);
        term_row_wrapped[r] = term_row_wrapped[r + 1];
        term_row_wrap_col[r] = term_row_wrap_col[r + 1];
        term_row_line_cols[r] = term_row_line_cols[r + 1];
    }
    term_memset(term_cells[rows - 1], ' ', TERM_MAX_COLS);
    term_row_wrapped[rows - 1] = 0u;
    term_row_wrap_col[rows - 1] = 0u;
    term_row_line_cols[rows - 1] = 0u;
}

/* Derive viewport cols/rows from committed client pixel dimensions without
 * discarding backing-grid columns outside a temporarily narrower viewport.
 * Anchors the cursor and recent output inside the new viewport on shrink.
 * Caller holds term_grid_lock. */
static void term_update_viewport_locked(uint32_t width, uint32_t height)
{
    int cols = (width > TERM_PAD_X * 2u)
               ? (int)((width - TERM_PAD_X * 2u) / FONT_WIDTH) : 1;
    int rows = (height > TERM_PAD_Y * 2u)
               ? (int)((height - TERM_PAD_Y * 2u) / FONT_HEIGHT) : 1;
    if (cols < 1) cols = 1;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows < 1) rows = 1;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;

    /* If shrinking vertically leaves the cursor below the new bottom row,
     * shift the backing rows up so the cursor and recent output remain visible. */
    if (cursor_row >= rows) {
        int shift = cursor_row - (rows - 1);
        int r;
        for (r = 0; r < rows; r++) {
            int src_r = r + shift;
            if (src_r < TERM_MAX_ROWS) {
                term_memcpy(term_cells[r], term_cells[src_r], TERM_MAX_COLS);
                term_row_wrapped[r] = term_row_wrapped[src_r];
                term_row_wrap_col[r] = term_row_wrap_col[src_r];
                term_row_line_cols[r] = term_row_line_cols[src_r];
            } else {
                term_memset(term_cells[r], ' ', TERM_MAX_COLS);
                term_row_wrapped[r] = 0u;
                term_row_wrap_col[r] = 0u;
                term_row_line_cols[r] = 0u;
            }
        }
        for (r = rows; r < TERM_MAX_ROWS; r++) {
            term_memset(term_cells[r], ' ', TERM_MAX_COLS);
            term_row_wrapped[r] = 0u;
            term_row_wrap_col[r] = 0u;
            term_row_line_cols[r] = 0u;
        }
        cursor_row = rows - 1;
    }
    /* Preserve logical cursor_col on horizontal shrink (never clamp it back
     * onto already-written cells) and record the active row's logical width so
     * direct backspace + space + replacement stays on the same logical row. */
    if (cursor_col > TERM_MAX_COLS)
        cursor_col = TERM_MAX_COLS;
    if (cursor_col < 0)
        cursor_col = 0;
    if (cursor_row >= 0 && cursor_row < TERM_MAX_ROWS && cursor_col > cols &&
        (int)term_row_line_cols[cursor_row] < cursor_col) {
        term_row_line_cols[cursor_row] = (uint8_t)cursor_col;
    }

    term_client_w = width;
    term_client_h = height;
    term_view_cols = cols;
    term_view_rows = rows;
    term_sync_view_col_off_locked(cols);
}

int terminal_get_view_col_offset(void)
{
    uint64_t gflags;
    int off;
    spin_lock_irqsave(&term_grid_lock, &gflags);
    off = term_view_col_off;
    spin_unlock_irqrestore(&term_grid_lock, gflags);
    return off;
}

/* ---- Lifecycle ---- */

static int term_window_valid(void)
{
    return (term_handle >= 0 && term_handle < WM_MAX_WINDOWS &&
            term_window_gen != 0u &&
            wm_get_window_generation(term_handle) == term_window_gen) ? 1 : 0;
}

static int term_pid_is_alive(uint32_t pid)
{
    struct task *t;
    if (pid == 0)
        return 0;
#ifdef KERNEL_TESTS
    if (term_test_is_alive_fn)
        return term_test_is_alive_fn(pid);
#endif
    t = task_get_by_pid(pid);
    return (t && __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != TASK_DEAD) ? 1 : 0;
}

static void term_reap_pid(uint32_t pid)
{
    if (pid == 0)
        return;
#ifdef KERNEL_TESTS
    if (term_test_cleanup_fn) {
        term_test_cleanup_fn(pid);
        return;
    }
#endif
    task_cleanup(pid);
}

static int term_spawn_shell_task(void)
{
#ifdef KERNEL_TESTS
    if (term_test_spawn_fn)
        return term_test_spawn_fn();
#endif
    return task_create(shell_loader_func, "ShellLoader");
}

static void term_write_cstr(const char *s)
{
    if (!s)
        return;
    while (*s)
        terminal_putchar(*s++);
}

static int term_has_live_shell_locked(void)
{
    if (term_shell_launching)
        return 1;
    if (term_shell_failed)
        return 0;
    return term_pid_is_alive(term_shell_pid);
}

static int term_has_live_shell(void)
{
    uint64_t flags;
    int alive;
    spin_lock_irqsave(&term_shell_lock, &flags);
    alive = term_has_live_shell_locked();
    spin_unlock_irqrestore(&term_shell_lock, flags);
    return alive;
}

uint32_t terminal_get_input_session_gen(void)
{
    return __atomic_load_n(&term_input_session_gen, __ATOMIC_ACQUIRE);
}

/* Establish a fresh terminal input session: advance the terminal-specific
 * session generation (so queued pre-session events are dropped on both live
 * and non-live terminal dispatch WITHOUT discarding queued input belonging to
 * other windows), then clear unread bytes in input_ring. */
static void term_reset_input_session(void)
{
    uint64_t flags;
    uint32_t new_gen = __atomic_add_fetch(&term_input_session_gen, 1u, __ATOMIC_ACQ_REL);
    input_reclaim_stale_terminal_events(new_gen);
    spin_lock_irqsave(&term_input_lock, &flags);
    ring_head = 0;
    ring_tail = 0;
    spin_unlock_irqrestore(&term_input_lock, flags);
}

void terminal_register_shell_pid(uint32_t pid)
{
    uint64_t flags;
    if (pid == 0)
        return;
    /* Track shell task ownership WITHOUT mutating term_session_active: if
     * boot terminal_open() failed, terminal_is_open() stays 0 so console and
     * serial fallback remain available to the shell. */
    spin_lock_irqsave(&term_shell_lock, &flags);
    term_shell_pid = pid;
    term_shell_launching = 0;
    __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_no_shell_notified, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&term_shell_lock, flags);
}

void terminal_report_shell_failure(uint32_t pid, const char *reason)
{
    uint64_t flags;
    /* Retain term_shell_pid until the loader actually reaches TASK_DEAD and
     * terminal_launch_from_desktop() reaps it via task_cleanup(), while
     * immediately flagging failure so unread input stops accumulating and
     * the terminal displays a visible retry diagnostic. */
    spin_lock_irqsave(&term_shell_lock, &flags);
    if (pid != 0 && (term_shell_pid == 0 || term_shell_pid == pid))
        term_shell_pid = pid;
    term_shell_launching = 0;
    __atomic_store_n(&term_shell_failed, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&term_shell_lock, flags);

    term_reset_input_session();
    if (terminal_is_open()) {
        term_write_cstr("\n[shell launch failed: ");
        term_write_cstr(reason ? reason : "unknown error");
        term_write_cstr(" -- click Start > Terminal to retry]\n");
    }
}

static void term_copy_cstr(char *dst, const char *src, uint32_t cap)
{
    uint32_t i = 0u;
    if (!dst || cap == 0u)
        return;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int term_ui_text_provider(int32_t window_handle, uint32_t window_gen,
                                 ui_text_surface_snapshot_t *out, void *ctx)
{
    wm_window_snapshot_t wsnap;
    int32_t client_x, client_y;
    uint64_t gflags;
    int rows, cols, col_off, eff_col, vis_col, last_row, r, c;
    uint32_t pos = 0u;

    (void)ctx;
    if (!out)
        return -1;

    /* Capture coherent screen-space window geometry OUTSIDE term_grid_lock. */
    if (wm_snapshot_window((int)window_handle, window_gen, &wsnap) != 0)
        return -1;
    client_x = wsnap.x + ((wsnap.flags & WM_FLAG_DECORATED) ? (int32_t)WM_BORDER_WIDTH : 0);
    client_y = wsnap.y + ((wsnap.flags & WM_FLAG_DECORATED) ? (int32_t)WM_TITLEBAR_HEIGHT : 0);

    spin_lock_irqsave(&term_grid_lock, &gflags);
    if (term_handle != (int)window_handle || term_window_gen == 0u ||
        term_window_gen != window_gen) {
        spin_unlock_irqrestore(&term_grid_lock, gflags);
        return -1;
    }

    term_copy_cstr(out->name, "Command Prompt Terminal", UI_ACCESS_NAME_MAX);
    term_copy_cstr(out->description, "Command Prompt character grid", UI_ACCESS_DESC_MAX);
    term_copy_cstr(out->inventory_id, "app.terminal.grid", UI_ACCESS_INVENTORY_MAX);
    out->x = client_x;
    out->y = client_y;
    out->w = wsnap.width;
    out->h = wsnap.height;
    out->fg_color = TERM_FG;
    out->bg_color = TERM_BG;

    rows = term_view_rows;
    cols = term_view_cols;
    if (rows < 0) rows = 0;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    if (cols < 0) cols = 0;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    out->rows = (uint32_t)rows;
    out->cols = (uint32_t)cols;
    out->readonly = 0u;

    term_sync_view_col_off_locked(cols);
    col_off = term_view_col_off;
    if (col_off < 0) col_off = 0;
    if (col_off > TERM_MAX_COLS) col_off = TERM_MAX_COLS;
    eff_col = term_effective_cursor_col_locked(cols);
    vis_col = eff_col - col_off;
    if (vis_col < 0) vis_col = 0;
    if (cols > 0 && vis_col >= cols) vis_col = cols - 1;
    out->caret_row = (cursor_row >= 0 && cursor_row < rows) ? (uint32_t)cursor_row : 0u;
    out->caret_col = (uint32_t)vis_col;

    last_row = (cursor_row >= 0 && cursor_row < rows) ? cursor_row : 0;
    for (r = rows - 1; r > last_row; r--) {
        int non_blank = 0;
        for (c = 0; c < cols && col_off + c < TERM_MAX_COLS; c++) {
            char ch = term_cells[r][col_off + c];
            if (ch != ' ' && ch != '\0') {
                non_blank = 1;
                break;
            }
        }
        if (non_blank) {
            last_row = r;
            break;
        }
    }

    {
        int first_row = last_row;
        uint32_t total_bytes = 0u;
        int row_end[TERM_MAX_ROWS];

        for (r = 0; r <= last_row && r < rows; r++) {
            int end_c = cols - 1;
            if (col_off + end_c >= TERM_MAX_COLS)
                end_c = TERM_MAX_COLS - col_off - 1;
            while (end_c >= 0 &&
                   (term_cells[r][col_off + end_c] == ' ' ||
                    term_cells[r][col_off + end_c] == '\0')) {
                end_c--;
            }
            row_end[r] = end_c;
        }

        /* Fit as many trailing rows ending at last_row (including cursor_row) as
         * possible into UI_ACCESS_VALUE_MAX - 1 bytes so recent output and the
         * active prompt are never silently dropped, and keep caret_row coherent. */
        for (r = last_row; r >= 0; r--) {
            uint32_t rlen = (row_end[r] >= 0) ? (uint32_t)(row_end[r] + 1) : 0u;
            uint32_t sep = (r < last_row) ? 1u : 0u;
            if (r < last_row && total_bytes + rlen + sep >= UI_ACCESS_VALUE_MAX)
                break;
            total_bytes += rlen + sep;
            first_row = r;
        }
        out->row_offset = (uint32_t)first_row;
        out->caret_row = (cursor_row >= 0 && cursor_row < rows) ? (uint32_t)cursor_row : 0u;

        for (r = first_row; r <= last_row && r < rows && pos + 1u < UI_ACCESS_VALUE_MAX; r++) {
            int end_c = row_end[r];
            for (c = 0; c <= end_c && pos + 1u < UI_ACCESS_VALUE_MAX; c++) {
                char ch = term_cells[r][col_off + c];
                out->text[pos++] = (ch >= 0x20 && ch < 0x7F) ? ch : ' ';
            }
            if (r < last_row && pos + 1u < UI_ACCESS_VALUE_MAX)
                out->text[pos++] = '\n';
        }
    }
    out->text[pos] = '\0';
    spin_unlock_irqrestore(&term_grid_lock, gflags);
    return 0;
}

static int term_ui_text_range_provider(int32_t window_handle, uint32_t window_gen,
                                       uint32_t start_row, uint32_t row_count,
                                       char *out_buf, uint32_t out_cap,
                                       uint32_t *out_len,
                                       uint32_t *out_caret_row,
                                       uint32_t *out_caret_col,
                                       uint32_t *out_total_rows,
                                       void *ctx)
{
    uint64_t gflags;
    int rows, cols, col_off, eff_col, vis_col;
    uint32_t end_row, r, pos = 0u;

    (void)ctx;
    if (!out_buf || out_cap == 0u)
        return -1;

    spin_lock_irqsave(&term_grid_lock, &gflags);
    if (term_handle != (int)window_handle || term_window_gen == 0u ||
        term_window_gen != window_gen) {
        spin_unlock_irqrestore(&term_grid_lock, gflags);
        return -1;
    }

    rows = term_view_rows;
    cols = term_view_cols;
    if (rows < 0) rows = 0;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    if (cols < 0) cols = 0;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;

    term_sync_view_col_off_locked(cols);
    col_off = term_view_col_off;
    if (col_off < 0) col_off = 0;
    if (col_off > TERM_MAX_COLS) col_off = TERM_MAX_COLS;
    eff_col = term_effective_cursor_col_locked(cols);
    vis_col = eff_col - col_off;
    if (vis_col < 0) vis_col = 0;
    if (cols > 0 && vis_col >= cols) vis_col = cols - 1;

    if (out_caret_row)
        *out_caret_row = (cursor_row >= 0 && cursor_row < rows) ? (uint32_t)cursor_row : 0u;
    if (out_caret_col)
        *out_caret_col = (uint32_t)vis_col;
    if (out_total_rows)
        *out_total_rows = (uint32_t)rows;

    if (row_count == 0u) {
        out_buf[0] = '\0';
        if (out_len)
            *out_len = 0u;
        spin_unlock_irqrestore(&term_grid_lock, gflags);
        return 0;
    }
    if (start_row >= (uint32_t)rows) {
        out_buf[0] = '\0';
        if (out_len)
            *out_len = 0u;
        spin_unlock_irqrestore(&term_grid_lock, gflags);
        return UI_ACCESS_ERR_NOT_FOUND;
    }

    {
        uint32_t avail_rows = (uint32_t)rows - start_row;
        uint32_t take_rows = (row_count < avail_rows) ? row_count : avail_rows;
        uint32_t needed = 0u;

        end_row = start_row + take_rows;
        for (r = start_row; r < end_row; r++) {
            int end_c = cols - 1;
            int c;
            uint32_t row_len;
            uint32_t copy_len;
            if (col_off + end_c >= TERM_MAX_COLS)
                end_c = TERM_MAX_COLS - col_off - 1;
            while (end_c >= 0 &&
                   (term_cells[r][col_off + end_c] == ' ' ||
                    term_cells[r][col_off + end_c] == '\0')) {
                end_c--;
            }
            row_len = (end_c >= 0) ? (uint32_t)(end_c + 1) : 0u;
            needed += row_len;
            if (pos + 1u < out_cap && row_len > 0u) {
                uint32_t rem = out_cap - 1u - pos;
                copy_len = (row_len < rem) ? row_len : rem;
                for (c = 0; c < (int)copy_len; c++) {
                    char ch = term_cells[r][col_off + c];
                    out_buf[pos++] = (ch >= 0x20 && ch < 0x7F) ? ch : ' ';
                }
            }
            if (r + 1u < end_row) {
                if (pos + 1u < out_cap)
                    out_buf[pos++] = '\n';
                needed++;
            }
        }
        out_buf[pos] = '\0';
        if (needed > pos) {
            if (out_len)
                *out_len = needed;
            spin_unlock_irqrestore(&term_grid_lock, gflags);
            return UI_ACCESS_ERR_NO_SPACE;
        }
        if (out_len)
            *out_len = pos;
    }
    spin_unlock_irqrestore(&term_grid_lock, gflags);
    return 0;
}

int terminal_open(void)
{
    int r, c;
    int new_handle;
    int reattach;

    if (term_window_valid()) {
        /* Already open with a live WM window: raise and focus so
         * Start > Terminal brings it forward without disturbing the session. */
        wm_raise_window(term_handle);
        wm_focus_window(term_handle);
        return 0;
    }

#ifdef KERNEL_TESTS
    if (term_test_create_window_fn)
        new_handle = term_test_create_window_fn();
    else
#endif
        new_handle = wm_create_window("Command Prompt",
                                      50, 30,
                                      TERM_PX_WIDTH, TERM_PX_HEIGHT,
                                      WM_DEFAULT_FLAGS);
    if (new_handle < 0) {
        if (!term_session_active && term_handle < 0) {
            int entering_degraded =
                (__atomic_exchange_n(&term_open_failed, 1, __ATOMIC_ACQ_REL) == 0);
            if (entering_degraded && !term_has_live_shell()) {
                term_reset_input_session();
                keyboard_console_clear();
            }
        }
        klog(LOG_ERROR, "TERM", "Failed to create window");
        return -1;
    }

    {
        int degraded_handover =
            (__atomic_load_n(&term_open_failed, __ATOMIC_ACQUIRE) != 0 &&
             !term_session_active && term_has_live_shell()) ? 1 : 0;

        reattach = (term_session_active && term_has_live_shell()) ? 1 : 0;
        __atomic_store_n(&term_open_failed, 0, __ATOMIC_RELEASE);
        if (!reattach) {
            uint64_t gflags;
            /* Fresh session (or degraded console-to-window handover): clear text
             * buffer and reset input session before publishing term_handle. */
            spin_lock_irqsave(&term_grid_lock, &gflags);
            for (r = 0; r < TERM_MAX_ROWS; r++) {
                term_row_wrapped[r] = 0u;
                term_row_wrap_col[r] = 0u;
                term_row_line_cols[r] = 0u;
                for (c = 0; c < TERM_MAX_COLS; c++)
                    term_cells[r][c] = ' ';
            }
            cursor_row = 0;
            cursor_col = 0;
            spin_unlock_irqrestore(&term_grid_lock, gflags);
            term_reset_input_session();
            if (degraded_handover) {
                /* Clear stranded fallback console bytes and inject Ctrl+C so
                 * the live shell cancels any hidden partial readline() prefix
                 * and prints a fresh prompt in the newly opened window. */
                keyboard_console_clear();
                terminal_key_input((char)3);
            }
            term_session_active = 1;
        }
    }

    {
        int32_t wx = 0, wy = 0;
        uint32_t cur_w = TERM_PX_WIDTH;
        uint32_t cur_h = TERM_PX_HEIGHT;
        uint64_t gflags;
        if (wm_get_framebuffer(new_handle) == (uint32_t *)0 ||
            wm_get_window_rect(new_handle, &wx, &wy, &cur_w, &cur_h) != 0 ||
            cur_w == 0u || cur_h == 0u) {
            cur_w = TERM_PX_WIDTH;
            cur_h = TERM_PX_HEIGHT;
        }
        spin_lock_irqsave(&term_grid_lock, &gflags);
        term_update_viewport_locked(cur_w, cur_h);
        spin_unlock_irqrestore(&term_grid_lock, gflags);
    }

    __atomic_store_n(&term_dirty, 1, __ATOMIC_RELEASE);
    if (term_handle >= 0)
        ui_access_mark_dirty((int32_t)term_handle);
    __atomic_store_n(&term_bg_dirty, 1, __ATOMIC_RELEASE);
    term_window_gen = wm_get_window_generation(new_handle);
    term_handle = new_handle;
    wm_set_window_accessible_metadata(new_handle, "Command Prompt terminal window",
                                      "app.terminal.main");
    if (ui_access_ready() && term_window_gen != 0u) {
        if (ui_access_register_text_provider((int32_t)new_handle, term_window_gen,
                                             term_ui_text_provider, (void *)0) == UI_ACCESS_OK) {
            (void)ui_access_set_text_range_provider((int32_t)new_handle, term_window_gen,
                                                    term_ui_text_range_provider);
        }
    }

    /* Fill window background */
    wm_fill_rect(term_handle, 0, 0, term_client_w, term_client_h, TERM_BG);

    /* Preserve Registry-replayed minimized state on initial open; explicit
     * relaunch when already open takes the term_window_valid() path above. */
    if ((wm_get_window_flags(term_handle) & WM_FLAG_MINIMIZED) == 0u) {
        wm_raise_window(term_handle);
        wm_focus_window(term_handle);
    }
    if (ui_access_ready())
        ui_access_rebuild_window((int32_t)term_handle);

    klog(LOG_INFO, "TERM", "Command Prompt window opened (%ux%u chars)",
           (uint64_t)term_view_cols, (uint64_t)term_view_rows);
    return 0;
}

int terminal_launch_from_desktop(void)
{
    uint64_t flags;
    uint32_t dead_pid = 0;
    int need_shell = 0;

    if (terminal_open() != 0)
        return -1;

    spin_lock_irqsave(&term_shell_lock, &flags);
    if (term_shell_launching) {
        need_shell = 0;
    } else if (term_shell_pid != 0) {
        if (term_pid_is_alive(term_shell_pid)) {
            if (term_shell_failed) {
                /* Failed loader is still unwinding to TASK_DEAD; refuse a
                 * concurrent launch so its PID is retained and reaped once
                 * dead on the next retry. */
                spin_unlock_irqrestore(&term_shell_lock, flags);
                return -1;
            }
            need_shell = 0;
        } else {
            dead_pid = term_shell_pid;
            term_shell_pid = 0;
            __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
            term_shell_launching = 1;
            need_shell = 1;
        }
    } else {
        __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
        term_shell_launching = 1;
        need_shell = 1;
    }
    spin_unlock_irqrestore(&term_shell_lock, flags);

    if (!need_shell)
        return 0;

    /* Reap dead shell resources (handles, stacks, CR3) before launching its
     * replacement; full PID slot recycling belongs to the scheduler's
     * stable-PID / slot-reuse layer. Flush pre-session input so unread or
     * queued commands from the exited session cannot run in the new shell. */
    if (dead_pid != 0)
        term_reap_pid(dead_pid);

    term_reset_input_session();

    {
        int new_pid = term_spawn_shell_task();
        spin_lock_irqsave(&term_shell_lock, &flags);
        if (new_pid < 0) {
            term_shell_launching = 0;
            __atomic_store_n(&term_shell_failed, 1, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&term_shell_lock, flags);
            klog(LOG_ERROR, "TERM", "Failed to launch shell task");
            term_write_cstr("\n[shell launch failed: task limit or OOM -- click Start > Terminal to retry]\n");
            return -1;
        }
        /* Only record new_pid if shell_loader_func has not already registered
         * (or reported failure) before we reacquired the lock. */
        if (term_shell_launching) {
            term_shell_pid = (uint32_t)new_pid;
            term_shell_launching = 0;
            __atomic_store_n(&term_no_shell_notified, 0, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&term_shell_lock, flags);
    }
    return 0;
}

void terminal_on_window_destroyed(int handle, uint32_t gen)
{
    uint32_t unreg_gen = 0u;
    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    if (term_handle == handle &&
        (term_window_gen == 0u || term_window_gen == gen)) {
        unreg_gen = (gen != 0u) ? gen : term_window_gen;
        term_handle = -1;
        term_window_gen = 0;
        if (!term_has_live_shell())
            term_session_active = 0;
    }
    if (unreg_gen != 0u && ui_access_ready())
        (void)ui_access_retire_text_provider_async((int32_t)handle, unreg_gen);
}

void terminal_close(void)
{
    int h = term_handle;
    uint32_t gen = term_window_gen;
    uint64_t flags;

    term_handle = -1;
    term_window_gen = 0;
    term_session_active = 0;
    spin_lock_irqsave(&term_shell_lock, &flags);
    term_shell_pid = 0;
    term_shell_launching = 0;
    __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_no_shell_notified, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&term_shell_lock, flags);

    if (h >= 0 && h < WM_MAX_WINDOWS && gen != 0u && ui_access_ready())
        (void)ui_access_retire_text_provider_async((int32_t)h, gen);

    if (h >= 0 && h < WM_MAX_WINDOWS && gen != 0u &&
        wm_get_window_generation(h) == gen) {
        wm_destroy_window(h);
    }
}

int terminal_matches_window(int handle, uint32_t gen)
{
    return (term_handle >= 0 && term_handle < WM_MAX_WINDOWS &&
            term_handle == handle &&
            term_window_gen != 0u && term_window_gen == gen) ? 1 : 0;
}

int terminal_is_open(void)
{
    return (term_session_active || term_handle >= 0) ? 1 : 0;
}

int terminal_needs_console_fallback(void)
{
    return (__atomic_load_n(&term_open_failed, __ATOMIC_ACQUIRE) != 0 &&
            !term_session_active && term_handle < 0 &&
            term_has_live_shell()) ? 1 : 0;
}

int terminal_get_handle(void)
{
    return term_handle;
}

/* ---- Output ---- */

void terminal_on_window_resized(int handle, uint32_t gen,
                                uint32_t width, uint32_t height)
{
    uint64_t gflags;
    if (!terminal_matches_window(handle, gen))
        return;
    if (width == 0u || height == 0u)
        return;
    spin_lock_irqsave(&term_grid_lock, &gflags);
    term_update_viewport_locked(width, height);
    spin_unlock_irqrestore(&term_grid_lock, gflags);
    __atomic_store_n(&term_bg_dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&term_dirty, 1, __ATOMIC_RELEASE);
    if (term_handle >= 0)
        ui_access_mark_dirty((int32_t)term_handle);
    wm_mark_dirty();
}

void terminal_get_viewport(int *out_cols, int *out_rows)
{
    uint64_t gflags;
    spin_lock_irqsave(&term_grid_lock, &gflags);
    if (out_cols) *out_cols = term_view_cols;
    if (out_rows) *out_rows = term_view_rows;
    spin_unlock_irqrestore(&term_grid_lock, gflags);
}

void terminal_putchar(char c)
{
    uint64_t gflags;
    int cols;
    int rows;

    if (!terminal_is_open())
        return;

    spin_lock_irqsave(&term_grid_lock, &gflags);
    cols = term_view_cols;
    rows = term_view_rows;
    if (cols < 1) cols = 1;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows < 1) rows = 1;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;

    switch (c) {
    case '\n':
        if (cursor_row >= 0 && cursor_row < rows) {
            term_row_wrapped[cursor_row] = 0u;
            term_row_wrap_col[cursor_row] = 0u;
            term_row_line_cols[cursor_row] = 0u;
        }
        cursor_col = 0;
        cursor_row++;
        break;

    case '\r':
        cursor_col = 0;
        break;

    case '\b':
        if (cursor_col > 0) {
            cursor_col--;
            if (cursor_row >= 0 && cursor_row < rows && cursor_col < TERM_MAX_COLS)
                term_cells[cursor_row][cursor_col] = ' ';
        } else if (cursor_row > 0 && term_row_wrapped[cursor_row - 1]) {
            /* Step back across a soft-wrapped row boundary using the exact
             * recorded wrap column (preserved even after a resize) without
             * truncating to the current narrower width or crossing hard newlines. */
            int prev_col = (int)term_row_wrap_col[cursor_row - 1];
            if (prev_col <= 0 || prev_col > TERM_MAX_COLS)
                prev_col = cols;
            term_row_wrapped[cursor_row - 1] = 0u;
            term_row_wrap_col[cursor_row - 1] = 0u;
            term_row_line_cols[cursor_row - 1] = (uint8_t)prev_col;
            cursor_row--;
            cursor_col = prev_col - 1;
            term_cells[cursor_row][cursor_col] = ' ';
        }
        break;

    case '\t':
        /* Tab to next 4-char boundary */
        cursor_col = (cursor_col + 4) & ~3;
        {
            int eff_cols = cols;
            if (cursor_row >= 0 && cursor_row < rows &&
                (int)term_row_line_cols[cursor_row] > eff_cols)
                eff_cols = (int)term_row_line_cols[cursor_row];
            if (cursor_col >= eff_cols) {
                if (cursor_row >= 0 && cursor_row < rows) {
                    term_row_wrapped[cursor_row] = 1u;
                    term_row_wrap_col[cursor_row] = (uint8_t)(eff_cols > TERM_MAX_COLS ? TERM_MAX_COLS : eff_cols);
                }
                cursor_col = 0;
                cursor_row++;
            }
        }
        break;

    default:
        if (c >= 32 && c <= 126) {
            int eff_cols = cols;
            if (cursor_row >= 0 && cursor_row < rows &&
                (int)term_row_line_cols[cursor_row] > eff_cols)
                eff_cols = (int)term_row_line_cols[cursor_row];
            if (cursor_col >= eff_cols) {
                if (cursor_row >= 0 && cursor_row < rows) {
                    term_row_wrapped[cursor_row] = 1u;
                    term_row_wrap_col[cursor_row] = (uint8_t)(eff_cols > TERM_MAX_COLS ? TERM_MAX_COLS : eff_cols);
                }
                cursor_col = 0;
                cursor_row++;
            }
            /* Scroll BEFORE writing term_cells so wrapping from the last
             * column of the bottom row never indexes past rows. */
            while (cursor_row >= rows) {
                scroll_up_locked(rows);
                cursor_row = rows - 1;
            }
            term_cells[cursor_row][cursor_col] = c;
            cursor_col++;
        }
        break;
    }

    /* Scroll if needed (for \n and \t) */
    while (cursor_row >= rows) {
        scroll_up_locked(rows);
        cursor_row = rows - 1;
    }
    term_sync_view_col_off_locked(cols);
    spin_unlock_irqrestore(&term_grid_lock, gflags);

    /* Publish terminal damage via term_dirty only: wm_needs_redraw() consumes
     * terminal_is_dirty() when no window drag is active, and end_drag() marks
     * WM dirty on release so output during a stationary drag never triggers
     * redundant full-screen composites while terminal_render() is skipped. */
    __atomic_store_n(&term_dirty, 1, __ATOMIC_RELEASE);
    if (term_handle >= 0)
        ui_access_mark_dirty((int32_t)term_handle);
}

void terminal_puts(const char *s, int len)
{
    int i;
    for (i = 0; i < len; i++) {
        if (s[i] == '\0')
            break;
        terminal_putchar(s[i]);
    }
}

/* ---- Input ring buffer (guarded by term_input_lock, declared above) ---- */

int terminal_key_input(char c)
{
    uint64_t flags;
    int next;
    int inserted = 0;
    if (__atomic_load_n(&term_shell_failed, __ATOMIC_ACQUIRE))
        return 0; /* Do not accumulate unread input for a failed/missing shell */
    if (input_is_live_desktop() && !term_has_live_shell()) {
        /* Guard against a failed boot task_create() (or exited shell) on a
         * live desktop: never accumulate unread input with no reader, and show
         * a one-time retry prompt until Start > Terminal launches a shell. */
        if (__atomic_exchange_n(&term_no_shell_notified, 1, __ATOMIC_ACQ_REL) == 0 &&
            terminal_is_open()) {
            term_write_cstr("\n[no active shell -- click Start > Terminal to launch]\n");
        }
        return 0;
    }
    spin_lock_irqsave(&term_input_lock, &flags);
    next = (ring_head + 1) % TERM_INPUT_BUF;
    if (next != ring_tail) {      /* drop on full */
        input_ring[ring_head] = c;
        ring_head = next;
        inserted = 1;
    }
    spin_unlock_irqrestore(&term_input_lock, flags);
    return inserted;
}

uint32_t terminal_input_free_space(void)
{
    uint64_t flags;
    uint32_t used;
    spin_lock_irqsave(&term_input_lock, &flags);
    used = (uint32_t)((ring_head - ring_tail + TERM_INPUT_BUF) % TERM_INPUT_BUF);
    spin_unlock_irqrestore(&term_input_lock, flags);
    return (uint32_t)(TERM_INPUT_BUF - 1) - used;
}

char terminal_trygetchar(void)
{
    char c;
    uint64_t flags;
    /* Drain queued keyboard events on demand ONLY when the live compositor is
     * not active (headless mode / pre-desktop tests), preserving single-owner
     * dispatch on the live desktop. */
    input_drain_key_events_on_demand();
    spin_lock_irqsave(&term_input_lock, &flags);
    if (ring_tail == ring_head) {
        spin_unlock_irqrestore(&term_input_lock, flags);
        return 0;  /* empty */
    }
    c = input_ring[ring_tail];
    ring_tail = (ring_tail + 1) % TERM_INPUT_BUF;
    spin_unlock_irqrestore(&term_input_lock, flags);
    return c;
}

/* ---- Introspection (desktop UI test framework hook) ------------------ */

int terminal_get_buffer(char *dest, int dest_capacity)
{
    int need = TERM_ROWS * TERM_COLS;
    int r;

    if (!dest || dest_capacity < need)
        return -1;

    if (!terminal_is_open())
        return 0;   /* terminal not open; honest zero-byte snapshot */

    /* term_cells is row-major; copy row-by-row into the flat dest. The
     * terminal driver lives in desktop-land where the compositor owns
     * mutation, not interrupt context, so a plain copy is safe at test
     * time (tests run in Phase 3 before the desktop compositor thread
     * starts). */
    {
        uint64_t gflags;
        spin_lock_irqsave(&term_grid_lock, &gflags);
        for (r = 0; r < TERM_ROWS; r++)
            term_memcpy(dest + r * TERM_COLS, term_cells[r], TERM_COLS);
        spin_unlock_irqrestore(&term_grid_lock, gflags);
    }

    return need;
}

int terminal_buffer_contains(const char *needle)
{
    int nlen = 0;
    int i, j;
    int rows, cols, total;
    int found = 0;
    uint64_t gflags;

    if (!needle || !terminal_is_open())
        return 0;

    while (needle[nlen] != '\0')
        nlen++;

    if (nlen == 0)
        return 0;

    /* Walk the active visible viewport (term_view_rows x term_view_cols
     * starting at term_view_col_off) under term_grid_lock so strings visible
     * on screen (including horizontally scrolled narrowed viewports) are found
     * while off-screen scrolled-out columns are excluded. */
    spin_lock_irqsave(&term_grid_lock, &gflags);
    rows = term_view_rows;
    cols = term_view_cols;
    if (rows < 1) rows = 1;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    if (cols < 1) cols = 1;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    {
        int col_off = term_view_col_off;
        if (col_off < 0) col_off = 0;
        if (col_off + cols > TERM_MAX_COLS) col_off = TERM_MAX_COLS - cols;
        total = rows * cols;
        if (nlen <= total) {
            for (i = 0; i + nlen <= total; i++) {
                int match = 1;
                for (j = 0; j < nlen; j++) {
                    int row = (i + j) / cols;
                    int col = (i + j) % cols;
                    if (term_cells[row][col_off + col] != needle[j]) {
                        match = 0;
                        break;
                    }
                }
                if (match) {
                    found = 1;
                    break;
                }
            }
        }
    }
    spin_unlock_irqrestore(&term_grid_lock, gflags);
    return found;
}

#ifdef KERNEL_TESTS
/* Test-only harness: initialize internal state without calling
 * wm_create_window. Bypasses the WM dependency so kernel tests (which
 * run in Phase 3 before the compositor starts) can exercise the
 * introspection API's success paths against a real term_cells grid.
 * Do NOT call terminal_render under this mode -- there is no backing
 * WM window. See include/desktop/terminal.h for the full contract. */
void terminal_test_force_open(void)
{
    int r, c;
    uint64_t flags;

    {
        uint64_t gflags;
        spin_lock_irqsave(&term_grid_lock, &gflags);
        for (r = 0; r < TERM_MAX_ROWS; r++) {
            term_row_wrapped[r] = 0u;
            term_row_wrap_col[r] = 0u;
            term_row_line_cols[r] = 0u;
            for (c = 0; c < TERM_MAX_COLS; c++)
                term_cells[r][c] = ' ';
        }
        cursor_row = 0;
        cursor_col = 0;
        term_update_viewport_locked(TERM_PX_WIDTH, TERM_PX_HEIGHT);
        spin_unlock_irqrestore(&term_grid_lock, gflags);
    }
    spin_lock_irqsave(&term_input_lock, &flags);
    ring_head = 0;
    ring_tail = 0;
    spin_unlock_irqrestore(&term_input_lock, flags);
    term_dirty = 0;
    term_window_gen = 0;
    term_session_active = 1;
    /* Publish the sentinel handle last (>= 0 makes terminal_is_open() true),
     * after the ring is reset -- same ordering as the real terminal_open. */
    term_handle = 0x7FFFFFFE;
}

void terminal_test_force_close(void)
{
    uint64_t flags;
    term_handle = -1;
    term_window_gen = 0;
    term_session_active = 0;
    spin_lock_irqsave(&term_shell_lock, &flags);
    term_shell_pid = 0;
    term_shell_launching = 0;
    __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_no_shell_notified, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&term_shell_lock, flags);
}

void terminal_test_bind_window(int handle, uint32_t gen)
{
    int r, c;
    uint64_t flags;

    {
        uint64_t gflags;
        spin_lock_irqsave(&term_grid_lock, &gflags);
        for (r = 0; r < TERM_MAX_ROWS; r++) {
            term_row_wrapped[r] = 0u;
            term_row_wrap_col[r] = 0u;
            term_row_line_cols[r] = 0u;
            for (c = 0; c < TERM_MAX_COLS; c++)
                term_cells[r][c] = ' ';
        }
        cursor_row = 0;
        cursor_col = 0;
        term_update_viewport_locked(TERM_PX_WIDTH, TERM_PX_HEIGHT);
        spin_unlock_irqrestore(&term_grid_lock, gflags);
    }
    spin_lock_irqsave(&term_input_lock, &flags);
    ring_head = 0;
    ring_tail = 0;
    spin_unlock_irqrestore(&term_input_lock, flags);
    term_dirty = 0;
    term_bg_dirty = 1;
    term_session_active = 1;
    __atomic_store_n(&term_shell_failed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_no_shell_notified, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_open_failed, 0, __ATOMIC_RELEASE);
    /* Keep the default 80x20 viewport for synthetic test window stubs (e.g.
     * wm_test_install_window(30, 30, 120, 80)) so existing buffer/wrap tests
     * are not shrunk to 13x4; resize tests call terminal_on_window_resized(). */
    term_window_gen = gen;
    term_handle = handle;
}

void terminal_test_reset_input_session(void)
{
    term_reset_input_session();
}

void terminal_test_set_shell_ops(int (*spawn_fn)(void),
                                 int (*is_alive_fn)(uint32_t pid),
                                 void (*cleanup_fn)(uint32_t pid))
{
    uint64_t flags;
    spin_lock_irqsave(&term_shell_lock, &flags);
    term_test_spawn_fn = spawn_fn;
    term_test_is_alive_fn = is_alive_fn;
    term_test_cleanup_fn = cleanup_fn;
    spin_unlock_irqrestore(&term_shell_lock, flags);
}

void terminal_test_set_window_creator(int (*create_fn)(void))
{
    term_test_create_window_fn = create_fn;
}
#endif

/* ---- Rendering ---- */

int terminal_is_dirty(void)
{
    if (!term_window_valid())
        return 0;
    /* Suppress full desktop redraws while minimized; pending term_dirty stays
     * latched so restoring the window schedules one repaint immediately. */
    if ((wm_get_window_flags(term_handle) & WM_FLAG_MINIMIZED) != 0u)
        return 0;
    return (__atomic_load_n(&term_dirty, __ATOMIC_ACQUIRE) != 0) ? 1 : 0;
}

void terminal_render(void)
{
    int r, c;
    int rows, cols, col_off, cur_r, cur_c;
    uint32_t px, py;
    uint32_t cw, ch;
    uint64_t gflags;

    if (!term_window_valid())
        return;
    if ((wm_get_window_flags(term_handle) & WM_FLAG_MINIMIZED) != 0u)
        return;
    if (__atomic_exchange_n(&term_dirty, 0, __ATOMIC_ACQ_REL) == 0)
        return;

    /* Capture coherent geometry, cursor, and visible grid in ONE lock acquisition
     * so concurrent shell scrolls can never tear rows across revisions. */
    spin_lock_irqsave(&term_grid_lock, &gflags);
    rows = term_view_rows;
    cols = term_view_cols;
    col_off = term_view_col_off;
    cur_r = cursor_row;
    cw = term_client_w ? term_client_w : TERM_PX_WIDTH;
    ch = term_client_h ? term_client_h : TERM_PX_HEIGHT;
    if (rows < 1) rows = 1;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    if (cols < 1) cols = 1;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    cur_c = term_effective_cursor_col_locked(cols);
    if (col_off < 0) col_off = 0;
    if (col_off + cols > TERM_MAX_COLS) col_off = TERM_MAX_COLS - cols;
    term_memcpy(term_render_snap, term_cells, (uint64_t)rows * TERM_MAX_COLS);
    spin_unlock_irqrestore(&term_grid_lock, gflags);

    /* Clear full client surface to TERM_BG only on open or viewport resize so
     * ordinary character output avoids redundant full-surface fills. */
    if (__atomic_exchange_n(&term_bg_dirty, 0, __ATOMIC_ACQ_REL) != 0)
        wm_fill_rect(term_handle, 0, 0, cw, ch, TERM_BG);

    {
        int vis_cur_c = cur_c - col_off;
        for (r = 0; r < rows; r++) {
            for (c = 0; c < cols; c++) {
                char ch_cell = term_render_snap[r][col_off + c];
                const uint8_t *glyph = font_get_glyph(ch_cell);
                uint32_t x0 = (uint32_t)c * FONT_WIDTH  + TERM_PAD_X;
                uint32_t y0 = (uint32_t)r * FONT_HEIGHT + TERM_PAD_Y;
                int is_cursor = (r == cur_r && c == vis_cur_c);
                uint32_t fg = is_cursor ? TERM_BG : TERM_FG;
                uint32_t bg = is_cursor ? TERM_FG : TERM_BG;

                for (py = 0; py < FONT_HEIGHT; py++) {
                    uint8_t row = glyph[py];
                    for (px = 0; px < FONT_WIDTH; px++) {
                        uint32_t clr = (row & (0x80 >> px)) ? fg : bg;
                        wm_put_pixel(term_handle, x0 + px, y0 + py, clr);
                    }
                }
            }
        }
    }

    wm_mark_dirty();
}
