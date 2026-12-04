/*
 * wubu_sc -- swap-chain present statistics read from DXGI.
 *
 * Opaque struct, minimal includes: callers never see DXGI here.
 */
#ifndef WUBU_SC_H
#define WUBU_SC_H

#include <windows.h>
#include <stddef.h>

typedef struct wubu_sc wubu_sc;

wubu_sc *wubu_sc_create(void);
void     wubu_sc_destroy(wubu_sc *s);
void     wubu_sc_reset(wubu_sc *s);

/* Once per successful Present. presentQpcMs must be on the same QPC-derived
   millisecond clock the caller uses elsewhere. */
void wubu_sc_sample(wubu_sc *s, void *swapChain, double presentQpcMs);

/* Format a one-line status note into buf; returns buf. */
const char *wubu_sc_note(const wubu_sc *s, char *buf, size_t n);

#endif /* WUBU_SC_H */
