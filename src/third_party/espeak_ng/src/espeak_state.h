/*
 * Newmota: the large writable arrays of eSpeak NG in one block that exists only
 * during a conversion. The macros keep the upstream names.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ESPEAK_NG_STATE_H
#define ESPEAK_NG_STATE_H

#include "phoneme.h"
#include "readclause.h"
#include "ssml.h"
#include "synthesize.h"
#include "translate.h"
#include "voice.h"

#define N_EMBEDDED_LIST  250
#define N_SSML_STACK     20
#define N_TRANSLATORS    3 // translator, translator2 and translator3

typedef struct {
	// synthdata.c
	PHONEME_TAB *phoneme_tab[N_PHONEME_TAB];
	PHONEME_TAB_LIST phoneme_tab_list[N_PHONEME_TABS];
	// phonemelist.c, synthesize.c
	PHONEME_LIST phoneme_list[N_PHONEME_LIST+1];
	PHONEME_LIST ph_list3[N_PHONEME_LIST];
	// translate.c
	PHONEME_LIST2 ph_list2[N_PHONEME_LIST];
	REPLACE_PHONEMES replace_phonemes[N_REPLACE_PHONEMES];
	unsigned int embedded_list[N_EMBEDDED_LIST];
	WORD_TAB words[N_CLAUSE_WORDS];
	WORD_TAB num_wtab[N_CLAUSE_WORDS];
	short charix[N_TR_SOURCE+4];
	char source[N_TR_SOURCE+40]; // extra space for embedded command & voice change info at end
	char word_phonemes[N_WORD_PHONEMES];
	wchar_t option_punctlist[N_PUNCTLIST];
	// readclause.c
	PARAM_STACK param_stack[N_PARAM_STACK];
	SSML_STACK ssml_stack[N_SSML_STACK];
	// voices.c
	voice_t voice;
	// tr_languages.c
	Translator translators[N_TRANSLATORS];
	bool translator_used[N_TRANSLATORS];
	// dictionary.c
	char *phon_out_buf;
	unsigned int phon_out_size;
} ESPEAK_STATE;

extern ESPEAK_STATE *espeak_state;

#define phoneme_tab       (espeak_state->phoneme_tab)
#define phoneme_tab_list  (espeak_state->phoneme_tab_list)
#define phoneme_list      (espeak_state->phoneme_list)
#define ph_list2          (espeak_state->ph_list2)
#define replace_phonemes  (espeak_state->replace_phonemes)
#define embedded_list     (espeak_state->embedded_list)
#define option_punctlist  (espeak_state->option_punctlist)
#define param_stack       (espeak_state->param_stack)
#define voice             (&espeak_state->voice)

#endif
