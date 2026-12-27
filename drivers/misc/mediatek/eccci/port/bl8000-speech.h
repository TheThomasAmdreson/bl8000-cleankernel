/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_SPEECH_PORT_H
#define BL8000_SPEECH_PORT_H
struct sk_buff;
#ifdef CONFIG_BL8000_MD_VOICE
int bl8000_speech_begin(void);
void bl8000_speech_revoke(void);
bool bl8000_speech_rx(struct sk_buff *skb);
#else
static inline int bl8000_speech_begin(void) { return 0; }
static inline void bl8000_speech_revoke(void) { }
#endif
#endif
