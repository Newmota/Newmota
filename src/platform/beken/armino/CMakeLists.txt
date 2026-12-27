# Newmota component of the AP image. The build adapter stages this file as the generated
# project's ap/CMakeLists.txt and writes newmota.cmake, which sets the NEWMOTA_* values, beside it.
include("${CMAKE_CURRENT_LIST_DIR}/newmota.cmake")
include("${NEWMOTA_FEATURE_DIR}/requirements.cmake")

set(newmota_includes
  ${NEWMOTA_CRYPTO_INCLUDE_DIRS}
  "${NEWMOTA_ROOT}/src/app"
  "${NEWMOTA_ROOT}/src/app/include"
  "${NEWMOTA_ROOT}/src/platform/include"
  "${NEWMOTA_ROOT}/src/platform/beken"
  "${NEWMOTA_ROOT}/src/third_party/littlefs"
  "${NEWMOTA_FEATURE_DIR}"
  "${NEWMOTA_HARDWARE_DIR}"
)
if(NEWMOTA_USE_MQTT)
  list(APPEND newmota_includes
    "${NEWMOTA_ROOT}/src/third_party/coremqtt/v2.3.1/include"
    "${NEWMOTA_ROOT}/src/third_party/coremqtt/v2.3.1/interface"
  )
endif()
if(NEWMOTA_USE_SDCARD)
  list(APPEND newmota_includes "${NEWMOTA_ROOT}/src/third_party/fatfs")
endif()
if(NEWMOTA_USE_BERRY)
  list(APPEND newmota_includes
    "${NEWMOTA_ROOT}/src/third_party/berry/src"
    "${NEWMOTA_BERRY_GENERATED_DIR}"
  )
endif()
if(NEWMOTA_USE_BLE OR NEWMOTA_USE_LVGL)
  list(APPEND newmota_includes "${NEWMOTA_ROOT}/src/third_party/berry_mapping/src")
endif()
if(NEWMOTA_USE_LVGL)
  list(APPEND newmota_includes
    "${NEWMOTA_ROOT}/src/third_party/lvgl"
    "${NEWMOTA_ROOT}/src/third_party/lvgl/src"
    "${NEWMOTA_ROOT}/src/third_party/lv_binding_berry/src"
    "${NEWMOTA_ROOT}/src/third_party/lv_binding_berry/generate"
    "${NEWMOTA_ROOT}/src/third_party/berry_ctypes"
  )
endif()

if(NEWMOTA_USE_AUDIO_SANOTTS)
  list(APPEND newmota_includes
    "${NEWMOTA_ROOT}/src/third_party/cmsis_dsp/Include"
    "${NEWMOTA_ROOT}/src/third_party/cmsis_dsp/PrivateInclude"
  )
endif()

set(newmota_requirements lwip_intf_v2_1)
if(NEWMOTA_USE_BLE)
  list(APPEND newmota_requirements bk_bluetooth)
endif()

armino_component_register(
  SRCS ${NEWMOTA_SOURCES}
  PRIV_INCLUDE_DIRS ${newmota_includes}
  PRIV_REQUIRES ${newmota_requirements}
)

target_compile_options(${COMPONENT_LIB} PRIVATE
  # The SDK compiles C++ as gnu++11; the target option follows it, so it wins.
  $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
  ${NEWMOTA_CRYPTO_DEFINES}
  NEWMOTA=1
  # Selects this SDK in the sources shared with the BDK adapters.
  NEWMOTA_BEKEN_ARMINO=1
  NEWMOTA_IMAGE_APPLICATION=1
  NEWMOTA_TARGET_NAME="${NEWMOTA_ENV}"
  NEWMOTA_CHIP_NAME="${NEWMOTA_CHIP}"
  NEWMOTA_SDK_VERSION="${NEWMOTA_SDK_VERSION}"
  NEWMOTA_SDK_REVISION="${NEWMOTA_SDK_REVISION}"
  NEWMOTA_FRAMEWORK_VERSION="${NEWMOTA_VERSION}"
  NEWMOTA_BUILD_DATE="${NEWMOTA_BUILD_DATE}"
  NEWMOTA_BUILD_TIME="${NEWMOTA_BUILD_TIME}"
  NEWMOTA_FLASH_BYTES=${NEWMOTA_FLASH_BYTES}
  NEWMOTA_APPLICATION_IMAGE_LIMIT=${NEWMOTA_APPLICATION_IMAGE_LIMIT}
  # Enable the shared mount implementation and its LittleFS 2.0 disk-version field.
  NEWMOTA_FILESYSTEM_ENABLED=1
  LFS_MULTIVERSION
  NEWMOTA_FILESYSTEM_OFFSET=${NEWMOTA_FILESYSTEM_OFFSET}
  NEWMOTA_FILESYSTEM_SIZE=${NEWMOTA_FILESYSTEM_SIZE}
  NEWMOTA_FILESYSTEM_BLOCK_SIZE=4096
)
if(NEWMOTA_USE_MQTT)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE MQTT_DO_NOT_USE_CUSTOM_CONFIG=1)
endif()
if(NEWMOTA_USE_BERRY)
  # Berry allocates through berry_malloc() in libc_runtime.cpp.
  target_compile_definitions(${COMPONENT_LIB} PRIVATE USE_BERRY_PSRAM=1)
endif()
if(NEWMOTA_USE_BERRY_IMAGE)
  # JPEGDEC.h includes Arduino.h here; only its two users see the stand-in, see its README.
  set_property(SOURCE
    "${NEWMOTA_ROOT}/src/app/services/berry/modules/img/img_module.cpp"
    "${NEWMOTA_ROOT}/src/third_party/jpegdec/port/jpegdec_port.cpp"
    APPEND PROPERTY INCLUDE_DIRECTORIES
    "${NEWMOTA_ROOT}/src/third_party/jpegdec/src"
    "${NEWMOTA_ROOT}/src/third_party/jpegdec/port/arduino"
  )
endif()
# Imported BearSSL and Berry intentionally test undefined macros.
foreach(source IN LISTS NEWMOTA_SOURCES)
  if(source MATCHES "^${NEWMOTA_ROOT}/src/third_party/(bearssl|berry)/src/")
    set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS -Wno-undef)
  elseif(source MATCHES "^${NEWMOTA_ROOT}/src/third_party/tasmota_audio/shine/")
    # The SDK compiles with -Wall -Werror.
    set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS -Wno-sign-compare)
  elseif(source MATCHES "^${NEWMOTA_ROOT}/src/third_party/cmsis_dsp/")
    # Arm's own build unrolls the loops too.
    set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS -O2)
    set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_DEFINITIONS ARM_MATH_LOOPUNROLL)
  endif()
endforeach()

if(NEWMOTA_USE_BERRY_TF_LITE)
  include("${NEWMOTA_ROOT}/src/platform/tflite_micro.cmake")
  newmota_use_tflite_micro(${COMPONENT_LIB} cmsis_nn)
endif()

target_link_libraries(${COMPONENT_LIB} INTERFACE m)
# The SDK's linker script mixes code and writable data in one segment; the chip ignores ELF flags.
target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--no-warn-rwx-segments)
if(NEWMOTA_USE_BLE)
  # ble.cpp says why the host's random numbers, completions and messages pass through it.
  target_link_options(${COMPONENT_LIB} INTERFACE
    -Wl,--wrap=rand -Wl,--wrap=gattc_send_complete_evt -Wl,--wrap=kernel_msg_send)
  # math.rand() keeps the C library's generator, which math.srand() makes repeatable.
  set_source_files_properties("${NEWMOTA_ROOT}/src/third_party/berry/src/be_mathlib.c"
    PROPERTIES COMPILE_DEFINITIONS "rand=__real_rand")
endif()
