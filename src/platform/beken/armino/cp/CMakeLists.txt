# Newmota component of the CP image. The build adapter stages this file as the generated
# project's cp/CMakeLists.txt.
armino_component_register(SRCS cp_main.c)

# The SDK's linker script mixes code and writable data in one segment; the chip ignores ELF flags.
target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--no-warn-rwx-segments)
