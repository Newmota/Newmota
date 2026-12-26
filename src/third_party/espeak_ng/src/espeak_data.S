/* Newmota: the trimmed English data of eSpeak NG, read in place from flash. */

	.section .rodata.espeak_data, "a"

	.balign 4
	.global espeak_phontab
espeak_phontab:
	.incbin "phontab"

	.balign 4
	.global espeak_phonindex
espeak_phonindex:
	.incbin "phonindex"

	.balign 4
	.global espeak_en_dict
espeak_en_dict:
	.incbin "en_dict"
