# Newmota component of the AP image. The build adapter stages this file as the generated
# project's ap/CMakeLists.txt and writes newmota.cmake beside it.
include("${CMAKE_CURRENT_LIST_DIR}/newmota.cmake")

armino_component_register(SRCS ${NEWMOTA_SOURCES})

# The SDK compiles C++ as gnu++11; the target option follows it, so it wins.
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
target_compile_definitions(${COMPONENT_LIB} PRIVATE NEWMOTA_VERSION="${NEWMOTA_VERSION}")
