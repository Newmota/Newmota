# eSpeak NG

The text-to-phoneme part of [eSpeak NG](https://github.com/espeak-ng/espeak-ng), commit
`724808c5a83f9ef95fdd0db886ba7ba537ff224a`, English only (GPL-3.0-or-later, `COPYING`; Unicode data
`COPYING.UCD`). `USE_AUDIO_SANOTTS` compiles it for [sanoTTS](../sanotts/README.md).
`src/espeak_text.h` is the interface. The sources need `-fsigned-char`.

Newmota normally keeps vendored sources unchanged. These are an exception, because upstream reads
its data from files and keeps large arrays in static RAM. Carry these patches over at an update:

- The large writable arrays are in one block, `espeak_state.h`, which the caller allocates for one
  conversion. Macros keep the upstream names.
- `synthdata.c` and `dictionary.c` use `phontab`, `phonindex` and `en_dict` in flash
  (`espeak_data.S`). File access, sound synthesis, SSML, phoneme tracing and voice files are removed.
- `NewTranslator` and `DeleteTranslator` use places in the state block.
- `speech.h` includes `machine/endian.h` where the C library has no `endian.h`, as on the BK7258.
- The unused `Read4Bytes()` is removed.
- `ctype.c` is from the bundled `ucd-tools`; `ucd_mini.c` replaces its Unicode tables with the
  ranges English text needs.

Newmota's own files are `config.h`, `espeak_state.h`, `espeak_text.*` and `espeak_data.S`. On the BK7258
`config.h` also replaces three `ctype.h` functions, because newlib's read outside their table for
non-ASCII text, and drops eSpeak NG's messages, which would link the C library's file functions.

## Data

`generate/trim_data.sh` rebuilds `data/` from the source tree and a desktop build of the same commit:
the English phoneme tables, the full English dictionary, and symbol names below U+2300 without emoji.
`generate/gen_ucd.c` writes `src/ucd_mini.c`.
