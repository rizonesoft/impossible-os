/* ============================================================================
 * input.h -- Kernel input modifier bitmap and query interface
 *
 * Tracks held modifier keys (left/right Shift, Ctrl, Alt, Win) across PS/2
 * and USB HID keyboards. The low 8 bits match the USB HID boot-protocol
 * modifier byte (byte 0) 1:1 so HID reports map without bit translation.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Individual modifier key bits (low 8 bits match USB HID boot-protocol byte 0) */
#define MOD_LCTRL   (1u << 0)   /* 0x0001 */
#define MOD_LSHIFT  (1u << 1)   /* 0x0002 */
#define MOD_LALT    (1u << 2)   /* 0x0004 */
#define MOD_LWIN    (1u << 3)   /* 0x0008 */
#define MOD_RCTRL   (1u << 4)   /* 0x0010 */
#define MOD_RSHIFT  (1u << 5)   /* 0x0020 */
#define MOD_RALT    (1u << 6)   /* 0x0040 */
#define MOD_RWIN    (1u << 7)   /* 0x0080 */

/* Combined side-agnostic masks */
#define MOD_CTRL    (MOD_LCTRL  | MOD_RCTRL)
#define MOD_SHIFT   (MOD_LSHIFT | MOD_RSHIFT)
#define MOD_ALT     (MOD_LALT   | MOD_RALT)
#define MOD_WIN     (MOD_LWIN   | MOD_RWIN)
#define MOD_MASK    0x00FFu

/* Return the current combined modifier bitmap (PS/2 OR all active USB HID
 * keyboards). Lock-free atomic read; safe in both IRQ and thread context. */
uint16_t input_get_modifiers(void);
