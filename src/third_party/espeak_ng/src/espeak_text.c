/*
 * Newmota: text to IPA phonemes with eSpeak NG, English, data in flash, no files.
 * Replaces espeak_ng_Initialize, LoadVoice("en") and espeak_TextToPhonemesWithTerminator.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "config.h"

#include <stdlib.h>

#include <espeak-ng/espeak_ng.h>
#include <espeak-ng/speak_lib.h>
#include <espeak-ng/encoding.h>

#include "dictionary.h"
#include "setlengths.h"
#include "soundicon.h"
#include "synthdata.h"
#include "espeak_state.h"
#include "espeak_text.h"

ESPEAK_STATE *espeak_state = NULL;

// What the left-out synthesis files define for the text files.
int n_phoneme_list = 0;
int embedded_value[N_EMBEDDED_VALUES];
const int embedded_default[N_EMBEDDED_VALUES] = { 0, 50, espeakRATE_NORMAL, 100, 50, 0, 0, 0, espeakRATE_NORMAL, 0, 0, 0, 0, 0, 0 };

void SetLengthMods(Translator *tr, int value)
{
	(void)tr;
	(void)value;
}

int LookupSoundicon(int c)
{
	(void)c;
	return -1;
}

size_t espeak_text_state_size(void)
{
	return sizeof(ESPEAK_STATE);
}

void espeak_text_open(void *state)
{
	espeak_state = state;
	LoadPhData();
	translator = SelectTranslator("en");
	translator2 = NULL;
	translator3 = NULL;
	translator->phoneme_tab_ix = voice->phoneme_tab_ix = SelectPhonemeTableName("en");
	LoadDictionary(translator, "en", 0);
	InitText(0);
	p_decoder = create_text_decoder();
}

const char *espeak_text_next(const char **text, int *terminator)
{
	if (p_decoder == NULL || text_decoder_decode_string_multibyte(p_decoder, *text, translator->encoding, espeakCHARS_AUTO) != ENS_OK) {
		*text = NULL;
		return "";
	}
	TranslateClauseWithTerminator(translator, NULL, NULL, terminator);
	*text = text_decoder_get_buffer(p_decoder);
	return GetTranslatedPhonemeString(espeakPHONEMES_IPA);
}

void espeak_text_close(void)
{
	destroy_text_decoder(p_decoder);
	p_decoder = NULL;
	free(espeak_state->phon_out_buf);
	espeak_state = NULL;
}
