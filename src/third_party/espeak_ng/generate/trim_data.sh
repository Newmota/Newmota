#!/bin/sh
# Rebuilds ../data: usage trim_data.sh <espeak-ng source tree> <built espeak-ng program> <empty folder>
set -e
source=$1 program=$2 work=$3
data=$(cd "$(dirname "$0")/../data" && pwd)
mkdir -p "$work/espeak-ng-data/lang/gmw" "$work/dictsource"
cp -R "$source/phsource" "$work/"
cp "$source/espeak-ng-data/lang/gmw/en" "$source/espeak-ng-data/lang/gmw/en-US" "$work/espeak-ng-data/lang/gmw/"
cp "$source/dictsource/en_list" "$source/dictsource/en_rules" "$work/dictsource/"

# English phoneme tables only.
last=$(($(grep -n '^phonemetable base2 base1' "$source/phsource/phonemes" | cut -d: -f1) - 1))
{
	head -n "$last" "$source/phsource/phonemes"
	printf 'phonemetable en base1\ninclude ph_english\nphonemetable en-us en\ninclude ph_english_us\n'
} > "$work/phsource/phonemes"

# Of the emoji names only those of single symbols below U+2300.
python3 -I - "$source/dictsource/en_emoji" "$work/dictsource/en_emoji" << 'EOF'
import sys

with open(sys.argv[1], encoding="utf8") as names, open(sys.argv[2], "w", encoding="utf8") as kept:
    for line in names:
        word = line.split()[:1]
        if line.startswith("$") or (word and len(word[0]) == 1 and 0x21 <= ord(word[0]) < 0x2300):
            kept.write(line)
EOF

export ESPEAK_DATA_PATH="$work"
(cd "$work" && "$program" --compile-intonations)
(cd "$work/phsource" && "$program" --compile-phonemes)
(cd "$work/dictsource" && "$program" --compile=en)
cp "$work/espeak-ng-data/phontab" "$work/espeak-ng-data/phonindex" "$work/espeak-ng-data/en_dict" "$data/"
