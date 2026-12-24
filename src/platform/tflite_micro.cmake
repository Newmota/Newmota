# TensorFlow Lite Micro for USE_BERRY_TF_LITE, shared by the ESP-IDF, Pico and Armino builds.
# tools/newmota/tflite.py selects the sources.

# Adds what the sources in NEWMOTA_SOURCES need to TARGET. LIBRARY is esp_nn or cmsis_nn.
function(newmota_use_tflite_micro target library)
  set(third_party "${NEWMOTA_ROOT}/src/third_party")
  target_include_directories(${target} PRIVATE
    "${third_party}/tflite_micro"
    "${third_party}/tflite_micro/third_party/flatbuffers/include"
  )
  # They change structures in the headers, so the driver needs them as well.
  target_compile_definitions(${target} PRIVATE
    TF_LITE_STATIC_MEMORY
    TF_LITE_DISABLE_X86_NEON
    FLATBUFFERS_LOCALE_INDEPENDENT=0
    FLATBUFFERS_PREFER_PRINTF=1
  )
  if(library STREQUAL "esp_nn")
    target_include_directories(${target} PRIVATE
      "${third_party}/esp_nn/include"
      "${third_party}/esp_nn/src/common"
    )
    # esp-nn's Kconfig is not vendored.
    target_compile_definitions(${target} PRIVATE ESP_NN CONFIG_NN_OPTIMIZED=1)
  else()
    target_include_directories(${target} PRIVATE
      "${third_party}/cmsis_nn"
      "${third_party}/cmsis_nn/Include"
    )
    target_compile_definitions(${target} PRIVATE CMSIS_NN)
  endif()
  foreach(source IN LISTS NEWMOTA_SOURCES)
    if(source MATCHES "^${third_party}/(esp_nn|cmsis_nn)/.*\\.c$")
      # The arithmetic itself: speed before size.
      set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS -O2)
    endif()
    if(source MATCHES "^${third_party}/esp_nn/.*\\.c$")
      # Its headers define helpers that not every file uses; upstream sets this option as well.
      set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS -Wno-unused-function)
    endif()
  endforeach()
endfunction()
