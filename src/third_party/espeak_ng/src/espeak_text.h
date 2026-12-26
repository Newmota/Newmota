/*
 * Newmota: text to IPA phonemes with eSpeak NG, English, data in flash, no files.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ESPEAK_NG_TEXT_H
#define ESPEAK_NG_TEXT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

// Clause ends in *terminator & ESPEAK_CLAUSE_MASK, the CLAUSE_* values of translate.h.
#define ESPEAK_CLAUSE_MASK        0x000FFFFF
#define ESPEAK_CLAUSE_SENTENCE    0x00080000
#define ESPEAK_CLAUSE_PERIOD      (40 | 0x00080000)
#define ESPEAK_CLAUSE_QUESTION    (40 | 0x00002000 | 0x00080000)
#define ESPEAK_CLAUSE_EXCLAMATION (45 | 0x00003000 | 0x00080000)
#define ESPEAK_CLAUSE_COMMA       (20 | 0x00001000 | 0x00040000)
#define ESPEAK_CLAUSE_COLON       (30 | 0x00040000)
#define ESPEAK_CLAUSE_SEMICOLON   (30 | 0x00001000 | 0x00040000)

// Trimmed data, see espeak_data.S.
extern const unsigned char espeak_phontab[];
extern const unsigned short espeak_phonindex[];
extern const unsigned char espeak_en_dict[];

// One conversion at a time. The state is a zeroed block of espeak_text_state_size() bytes that
// the caller keeps until espeak_text_close; text is UTF-8.
size_t espeak_text_state_size(void);
void espeak_text_open(void *state);
// The IPA phonemes of the next clause, valid until the next call. *text advances and is NULL
// after the last clause.
const char *espeak_text_next(const char **text, int *terminator);
void espeak_text_close(void);

#ifdef __cplusplus
}
#endif

#endif
