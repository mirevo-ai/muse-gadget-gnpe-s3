#pragma once
#include "led_status.h"
/* GNPE Pocket-Dongle-S3 ST7735 80x160 status face (display only; pairing
 * press semantics unchanged). Call init once, then feed every state. */
void gnpe_face_init(void);
void gnpe_face_set_state(led_state_t state);
/* Client-display push (display only; never executes an approval).
 * kind: 0=info, 1=activity, 2=approval. ASCII text, shown for hold_s. */
void gnpe_face_notify(int kind, const char *text, int hold_s);
