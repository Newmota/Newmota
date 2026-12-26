/* Newmota: the weights of kristin-nano, read in place from flash. */

	.section .rodata.nano_voice_data, "a"

	.balign 16
	.global nano_voice_front
nano_voice_front:
	.incbin "front_q8.bin"

	.balign 4
	.global nano_voice_decoder
nano_voice_decoder:
	.incbin "decoder_f16.bin"
