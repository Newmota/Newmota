# Newmota component of the CP image. The build adapter stages this file as the generated
# project's cp/CMakeLists.txt.
armino_component_register(SRCS cp_main.c secure_random.c PRIV_REQUIRES psa_mbedtls)

# The SDK's linker script mixes code and writable data in one segment; the chip ignores ELF flags.
target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--no-warn-rwx-segments)

# These take their random numbers from libc rand(); secure_random.c replaces them.
target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--wrap=os_get_random
    -Wl,--wrap=mbedtls_hardware_poll -Wl,--wrap=ecc_gen_new_secret_key -Wl,--wrap=ble_aes_rand)
