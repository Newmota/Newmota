// SPDX-License-Identifier: GPL-3.0-or-later
// Newmota: text to the phoneme ids of kristin-nano with eSpeak NG, as sanoTTS'
// pypkg/sanotts/piper_front.py and Piper 1.8 do it.

#include <stdbool.h>

#include "espeak_text.h"
#include "nano_voice.h"

enum { ID_BEGIN = 1 };

// phoneme_id_map of the voice's piper-phoneme-config.json, sorted by code point.
static const struct {
    uint16_t code;
    uint8_t id;
} k_ids[] = {
    {0x0020, 3}, {0x0021, 4}, {0x0022, 150}, {0x0023, 149}, {0x0027, 5}, {0x0028, 6}, {0x0029, 7},
    {0x002c, 8}, {0x002d, 9}, {0x002e, 10}, {0x0030, 130}, {0x0031, 131}, {0x0032, 132},
    {0x0033, 133}, {0x0034, 134}, {0x0035, 135}, {0x0036, 136}, {0x0037, 137}, {0x0038, 138},
    {0x0039, 139}, {0x003a, 11}, {0x003b, 12}, {0x003f, 13}, {0x0058, 156}, {0x0061, 14},
    {0x0062, 15}, {0x0063, 16}, {0x0064, 17}, {0x0065, 18}, {0x0066, 19}, {0x0067, 154},
    {0x0068, 20}, {0x0069, 21}, {0x006a, 22}, {0x006b, 23}, {0x006c, 24}, {0x006d, 25},
    {0x006e, 26}, {0x006f, 27}, {0x0070, 28}, {0x0071, 29}, {0x0072, 30}, {0x0073, 31},
    {0x0074, 32}, {0x0075, 33}, {0x0076, 34}, {0x0077, 35}, {0x0078, 36}, {0x0079, 37},
    {0x007a, 38}, {0x00e6, 39}, {0x00e7, 40}, {0x00f0, 41}, {0x00f8, 42}, {0x0127, 43},
    {0x014b, 44}, {0x0153, 45}, {0x01c0, 46}, {0x01c1, 47}, {0x01c2, 48}, {0x01c3, 49},
    {0x0250, 50}, {0x0251, 51}, {0x0252, 52}, {0x0253, 53}, {0x0254, 54}, {0x0255, 55},
    {0x0256, 56}, {0x0257, 57}, {0x0258, 58}, {0x0259, 59}, {0x025a, 60}, {0x025b, 61},
    {0x025c, 62}, {0x025e, 63}, {0x025f, 64}, {0x0260, 65}, {0x0261, 66}, {0x0262, 67},
    {0x0263, 68}, {0x0264, 69}, {0x0265, 70}, {0x0266, 71}, {0x0267, 72}, {0x0268, 73},
    {0x026a, 74}, {0x026b, 75}, {0x026c, 76}, {0x026d, 77}, {0x026e, 78}, {0x026f, 79},
    {0x0270, 80}, {0x0271, 81}, {0x0272, 82}, {0x0273, 83}, {0x0274, 84}, {0x0275, 85},
    {0x0276, 86}, {0x0278, 87}, {0x0279, 88}, {0x027a, 89}, {0x027b, 90}, {0x027d, 91},
    {0x027e, 92}, {0x0280, 93}, {0x0281, 94}, {0x0282, 95}, {0x0283, 96}, {0x0284, 97},
    {0x0288, 98}, {0x0289, 99}, {0x028a, 100}, {0x028b, 101}, {0x028c, 102}, {0x028d, 103},
    {0x028e, 104}, {0x028f, 105}, {0x0290, 106}, {0x0291, 107}, {0x0292, 108}, {0x0294, 109},
    {0x0295, 110}, {0x0298, 111}, {0x0299, 112}, {0x029b, 113}, {0x029c, 114}, {0x029d, 115},
    {0x029f, 116}, {0x02a1, 117}, {0x02a2, 118}, {0x02a6, 155}, {0x02b0, 145}, {0x02b2, 119},
    {0x02c8, 120}, {0x02cc, 121}, {0x02d0, 122}, {0x02d1, 123}, {0x02de, 124}, {0x02e4, 146},
    {0x0303, 141}, {0x0327, 140}, {0x0329, 144}, {0x032a, 142}, {0x032f, 143}, {0x033a, 152},
    {0x033b, 153}, {0x03b2, 125}, {0x03b5, 147}, {0x03b8, 126}, {0x03c7, 127}, {0x1d7b, 128},
    {0x2191, 151}, {0x2193, 148}, {0x2c71, 129},
};

typedef struct {
    uint8_t *ids;
    int count;
    int capacity;
} id_list;

static void add(id_list *list, uint32_t code) {
    int low = 0, high = (int)(sizeof(k_ids) / sizeof(k_ids[0])) - 1;
    if (code == 0xe7) {  // The only composed letter in eSpeak's IPA; the voice knows it decomposed.
        add(list, 'c');
        add(list, 0x327);
        return;
    }
    while (low < high) {
        int middle = (low + high) / 2;
        if (k_ids[middle].code < code) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    // One place stays free for the end of the sentence.
    if (k_ids[low].code == code && list->count < list->capacity - 1) {
        list->ids[list->count++] = k_ids[low].id;
    }
}

static uint32_t next_code(const char **text) {
    const uint8_t *byte = (const uint8_t *)*text;
    uint32_t code = *byte++;
    if (code >= 0xc0) {
        code &= code < 0xe0 ? 0x1f : 0x0f;
        while ((*byte & 0xc0) == 0x80) {
            code = code << 6 | (*byte++ & 0x3f);
        }
    }
    *text = (const char *)byte;
    return code;
}

int nano_voice_ids(const char *text, void *espeak_state, uint8_t *ids, int capacity) {
    id_list list = {ids, 0, capacity};
    int begin = 0;
    espeak_text_open(espeak_state);
    while (text != NULL) {
        int terminator = 0;
        const char *phonemes = espeak_text_next(&text, &terminator);
        bool language = false;
        if (list.count == begin && list.count < capacity - 1) {
            ids[list.count++] = ID_BEGIN;
        }
        while (*phonemes != 0) {
            uint32_t code = next_code(&phonemes);
            if (code == '(') {  // "(en-us)" marks a change of language.
                language = true;
            } else if (code == ')') {
                language = false;
            } else if (!language) {
                add(&list, code);
            }
        }
        terminator &= ESPEAK_CLAUSE_MASK;
        switch (terminator) {
            case ESPEAK_CLAUSE_PERIOD:
                add(&list, '.');
                break;
            case ESPEAK_CLAUSE_QUESTION:
                add(&list, '?');
                break;
            case ESPEAK_CLAUSE_EXCLAMATION:
                add(&list, '!');
                break;
            case ESPEAK_CLAUSE_COMMA:
                add(&list, ',');
                add(&list, ' ');
                break;
            case ESPEAK_CLAUSE_COLON:
                add(&list, ':');
                add(&list, ' ');
                break;
            case ESPEAK_CLAUSE_SEMICOLON:
                add(&list, ';');
                add(&list, ' ');
                break;
            default:
                break;
        }
        if ((terminator & ESPEAK_CLAUSE_SENTENCE) != 0 || text == NULL) {
            if (list.count > begin + 1) {
                ids[list.count++] = NANO_VOICE_ID_END;
            } else {
                list.count = begin;
            }
            begin = list.count;
        }
    }
    espeak_text_close();
    return list.count;
}
