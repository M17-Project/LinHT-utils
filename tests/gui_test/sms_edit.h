/* SPDX-License-Identifier: GPL-3.0-or-later */
// Text entry with the LinHT keypad: multi-tap (Abc, abc, ABC), digits and T9.
// No display and no radio code in here, so that it can be tested on a PC.
#ifndef SMS_EDIT_H
#define SMS_EDIT_H

#include <stdbool.h>
#include <stdint.h>

#define SMS_MAX 160		// characters, an M17 packet would hold 821
#define SMS_WORD_MAX 24 // digits of one T9 word
#define SMS_TAP_MS 900	// a multi-tap letter is taken over after this

// in the order of the # key, the first is the default
enum sms_mode
{
	SMS_ABC_CAP, // multi-tap, a capital at the start of a sentence
	SMS_ABC,	 // multi-tap, lower case
	SMS_ABC_UP,	 // multi-tap, upper case
	SMS_123,
	SMS_T9,		 // a capital at the start of a sentence
	SMS_MODES
};

typedef struct
{
	char text[SMS_MAX + 1];
	char code[SMS_WORD_MAX + 1]; // the digits of the word being typed
	uint8_t next;				 // number of '*' presses for this word
	enum sms_mode mode;
	char tap_key; // multi-tap key in progress, 0 if none
	uint8_t tap_n;
	uint32_t tap_ms;
	uint16_t max; // characters, at most SMS_MAX
	bool call;	  // an M17 address: A-Z 0-9 - / . with # or @ALL
} sms_edit_t;

void sms_init(sms_edit_t *e);
// with a limit (max <= SMS_MAX) and in the M17 address mode if call
void sms_init_as(sms_edit_t *e, unsigned max, bool call, const char *text);
// an M17 address as libm17 encodes it: @ALL, or up to 9 characters
// A-Z 0-9 - / . with an optional leading #
bool sms_call_valid(const char *c);
// a key: '0'..'9', '*', '#' (next mode) or '<' (delete). now is in ms.
void sms_key(sms_edit_t *e, char key, uint32_t now);
// take over a multi-tap letter after its time, true if the state changed
bool sms_tick(sms_edit_t *e, uint32_t now);
// take over whatever is being typed
void sms_commit(sms_edit_t *e);
// the text with the word being typed, out holds SMS_MAX + SMS_WORD_MAX + 1
void sms_view(const sms_edit_t *e, char *out, unsigned size);
// false while a T9 code has no word in the dictionary
bool sms_word_known(const sms_edit_t *e);
// the name of the mode as shown: "Abc", "abc", "ABC", "123", "T9"
const char *sms_mode_name(const sms_edit_t *e);

#endif
