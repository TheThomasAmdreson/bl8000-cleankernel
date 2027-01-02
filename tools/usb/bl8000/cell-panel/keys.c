// SPDX-License-Identifier: GPL-2.0-only
#include "panel.h"
#include <string.h>

unsigned unit_size(unsigned char c)
{
	return c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
}

unsigned unit_count(const char *s)
{
	unsigned n = 0;
	for (;*s; s+=unit_size((unsigned char)*s))
		++n;
	return n;
}

/* The only source of text is a key drawn from this list. */
const char *row_keys(const struct input *e, unsigned row)
{
	static const char *const keys[][4] = {
		{"qwertyuiop","asdfghjkl","zxcvbnm"," .,-'?!"},
		{"QWERTYUIOP","ASDFGHJKL","ZXCVBNM"," .,-'?!"},
		{"йцукенгшщзх","фывапролджэ","ячсмитьбюъ","ё .,-?!"},
		{"ЙЦУКЕНГШЩЗХ","ФЫВАПРОЛДЖЭ","ЯЧСМИТЬБЮЪ","Ё .,-?!"},
		{"1234567890","+-=/:@#%_","!?.*,()&"," []'\"<>"},
		{"123","456","789","+0"},
		{"123","456","789","0"},
		{"qwertyuiop","asdfghjkl","zxcvbnm",".-"},
		{"QWERTYUIOP","ASDFGHJKL","ZXCVBNM",".-"},
		{"1234567890",".-","",""},
		{"123","456","789","*0#"}
	};
	unsigned index;
	switch (e->prompt) {
	case TONE_DIGIT: index=10; break;
	case DESTINATION: index=5; break;
	case PLMN: index=6; break;
	case SEND_WORD: index=1; break;
	case APN: index=e->layout==2 ? 9 : 7+e->caps; break;
	default: index=e->layout==2 ? 4 : (2*e->layout+e->caps); break;
	}
	return row<4 && index<11 ? keys[index][row] : "";
}

bool input_ready(const struct input *e)
{
	size_t n = strlen(e->text);
	switch (e->prompt) {
	case DESTINATION:
		return n>(unsigned)(e->text[0]=='+') &&
			n<=15u+(unsigned)(e->text[0]=='+');
	case TONE_DIGIT: return n==1 && strchr("0123456789*#",e->text[0]);
	case PLMN: return n==5 || n==6;
	case APN: return n>0 && n<=99;
	case MESSAGE: return n>0 && n<ENTRY_CAP;
	case SEND_WORD: return !strcmp(e->text,"SEND");
	default: return false;
	}
}
