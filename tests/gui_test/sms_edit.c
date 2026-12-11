/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sms_edit.h"

#include <stdio.h>
#include <string.h>

#include <t9.h>
#include <t9/dict_en_sorted.h>
#include <t9/dict_en_offsets.h>

static const char *const call_chars[10] = {
	"0", "-/.1", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9"};
static const char *const tap_chars[10] = {
	" 0", ".,?!-/'@1", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9"};

void sms_init(sms_edit_t *e)
{
	memset(e, 0, sizeof(*e));
	e->max = SMS_MAX;
}

void sms_init_as(sms_edit_t *e, unsigned max, bool call, const char *text)
{
	sms_init(e);
	e->max = (uint16_t)(max < SMS_MAX ? max : SMS_MAX);
	e->call = call;
	if (call)
		e->mode = SMS_ABC_UP; // addresses are upper case
	snprintf(e->text, (size_t)e->max + 1, "%s", text ? text : "");
}

bool sms_call_valid(const char *c)
{
	size_t n = strlen(c);

	if (!strcmp(c, "@ALL"))
		return true;
	if (n == 0 || n > 9 || (c[0] == '#' && n == 1))
		return false;
	for (size_t i = c[0] == '#'; i < n; i++)
		if (!((c[i] >= 'A' && c[i] <= 'Z') || (c[i] >= '0' && c[i] <= '9') ||
			  c[i] == '-' || c[i] == '/' || c[i] == '.'))
			return false;
	return true;
}

// the word for the typed code, "" if the dictionary has none
static const char *t9_word(const sms_edit_t *e)
{
	// "234***": '*' selects the next word. The count wraps around in the
	// library, 255 presses are far more than words share one code.
	char c[SMS_WORD_MAX + 256];
	size_t n = strlen(e->code);

	memcpy(c, e->code, n);
	memset(c + n, '*', e->next);
	c[n + e->next] = 0;
	return getWordLog(dict_en_sorted, DICT_EN_WC, dict_en_offsets, c);
}

// the word as shown: the dictionary word, else the digits
static const char *cur_word(const sms_edit_t *e)
{
	const char *w;

	if (!e->code[0])
		return "";
	w = t9_word(e);
	return w[0] ? w : e->code;
}

// the first word of the text and of a sentence gets a capital letter
static bool sentence_start(const char *t)
{
	size_t n = strlen(t);

	while (n && t[n - 1] == ' ')
		n--;
	return n == 0 || t[n - 1] == '.' || t[n - 1] == '?' || t[n - 1] == '!';
}

// whether the next letter is a capital
static bool capital(const sms_edit_t *e)
{
	if (e->call || e->mode == SMS_ABC_UP)
		return true;
	return (e->mode == SMS_ABC_CAP || e->mode == SMS_T9) && sentence_start(e->text);
}

static void put(sms_edit_t *e, char c)
{
	size_t n = strlen(e->text);

	if (n >= e->max)
		return;
	if (c >= 'a' && c <= 'z' && capital(e))
		c = (char)(c - 'a' + 'A');
	e->text[n] = c;
	e->text[n + 1] = 0;
}

void sms_commit(sms_edit_t *e)
{
	char w[SMS_WORD_MAX + 1];

	e->tap_key = 0;
	if (!e->code[0])
		return;
	snprintf(w, sizeof(w), "%s", cur_word(e));
	e->code[0] = 0;
	e->next = 0;
	for (const char *p = w; *p; p++)
		put(e, *p);
}

bool sms_tick(sms_edit_t *e, uint32_t now)
{
	if (!e->tap_key || now - e->tap_ms < SMS_TAP_MS)
		return false;
	e->tap_key = 0;
	return true;
}

// next character of a key, or a new one when the key or the time differs
static void tap(sms_edit_t *e, char key, uint32_t now)
{
	const char *set = (e->call ? call_chars : tap_chars)[key - '0'];
	size_t n;

	if (e->tap_key == key && now - e->tap_ms < SMS_TAP_MS)
	{
		n = strlen(e->text);
		if (n)
			e->text[n - 1] = 0;
		e->tap_n = (uint8_t)((e->tap_n + 1) % strlen(set));
	}
	else
		e->tap_n = 0;
	n = strlen(e->text);
	put(e, set[e->tap_n]);
	e->tap_key = strlen(e->text) > n ? key : 0; // 0: the text is full
	e->tap_ms = now;
}

void sms_key(sms_edit_t *e, char key, uint32_t now)
{
	size_t n;

	if (e->call)
	{
		/* addresses: # and @ALL only at the start, then multi-tap */
		if (key == '#' && !e->text[0])
			put(e, '#');
		else if (key == '*' && !e->text[0] && e->max >= 4)
			snprintf(e->text, sizeof(e->text), "@ALL");
		else if (key == '<' || (key >= '0' && key <= '9'))
			goto keys;
		return;
	}
	if (key == '#')
	{
		sms_commit(e);
		e->mode = (enum sms_mode)((e->mode + 1) % SMS_MODES);
		return;
	}
keys:
	if (key == '<')
	{
		e->tap_key = 0;
		n = strlen(e->code);
		if (n)
		{
			e->code[n - 1] = 0;
			e->next = 0;
			return;
		}
		n = strlen(e->text);
		if (n)
			e->text[n - 1] = 0;
		return;
	}
	if (key == '*')
	{
		if (e->mode == SMS_T9 && e->code[0] && e->next < 255)
			e->next++;
		return;
	}
	if (key < '0' || key > '9')
		return;

	if (e->mode == SMS_123)
	{
		put(e, key);
		return;
	}
	if (e->mode != SMS_T9)
	{
		tap(e, key, now);
		return;
	}
	// T9: 2..9 spell a word, 0 ends it with a space, 1 is punctuation
	if (key == '0')
	{
		sms_commit(e);
		put(e, ' ');
		return;
	}
	if (key == '1')
	{
		if (e->code[0])
			sms_commit(e);
		tap(e, key, now);
		return;
	}
	e->tap_key = 0;
	n = strlen(e->code);
	if (n < SMS_WORD_MAX && strlen(e->text) + n < e->max)
	{
		e->code[n] = key;
		e->code[n + 1] = 0;
		e->next = 0;
	}
}

bool sms_word_known(const sms_edit_t *e)
{
	return !e->code[0] || t9_word(e)[0];
}

void sms_view(const sms_edit_t *e, char *out, unsigned size)
{
	char w[SMS_WORD_MAX + 1];

	snprintf(w, sizeof(w), "%s", cur_word(e));
	if (w[0] >= 'a' && w[0] <= 'z' && capital(e))
		w[0] = (char)(w[0] - 'a' + 'A');
	snprintf(out, size, "%s%s", e->text, w);
}

const char *sms_mode_name(const sms_edit_t *e)
{
	static const char *const name[SMS_MODES] = {"Abc", "abc", "ABC", "123", "T9-EN"};

	return e->mode < SMS_MODES ? name[e->mode] : "?";
}
