# Project setup and configuration commands.

.DEFAULT_GOAL := help

PYTHON := $(shell command -v uv >/dev/null 2>&1 && echo "uv run python" || echo "python3")
# Stamped when make starts so the total build time also covers prerequisite targets.
MAKE_STARTED := $(shell date +%s)
NEWMOTA = NEWMOTA_MAKE_STARTED=$(MAKE_STARTED) PYTHONPATH="$(CURDIR)/tools" $(PYTHON) -m newmota
UV := $(shell command -v uv >/dev/null 2>&1 && echo "uv" || echo "")
HOST_CXX ?= c++
HOST_CC ?= cc
ifneq ($(strip $(SDK_LOG_LEVEL)),)
export SDK_LOG_LEVEL
endif
ifneq ($(strip $(VERBOSE)),)
export NEWMOTA_VERBOSE := $(VERBOSE)
endif
ENV_FILES := $(wildcard config/env/*/*/*.yaml user_config/*.yaml)
ENV_TARGETS := $(basename $(notdir $(ENV_FILES)))
BOARD_FILES := $(wildcard config/boards/*/*.json)
BOARD_TARGETS := $(basename $(notdir $(BOARD_FILES)))
BOARD_ONLY_TARGETS := $(filter-out $(ENV_TARGETS),$(BOARD_TARGETS))
# Recursive assignment: the Python query only runs for the crypto host targets.
# newmota.crypto owns the selected sources and the defines they need, so this
# Makefile never repeats them.
BEARSSL_HOST = $(shell PYTHONPATH=tools $(PYTHON) -c 'from newmota.crypto import host_build_inputs; print(" ".join(host_build_inputs()))')
BEARSSL_ROOT = src/third_party/bearssl
BEARSSL_SRC = $(filter %.c,$(BEARSSL_HOST))
BEARSSL_OBJ = $(patsubst src/%.c,build/host/crypto/%.o,$(BEARSSL_SRC))
# Vendored sources keep -Wall -Wextra without the project's -Wconversion/-Werror
# pair, which rejects BearSSL's fixed-width arithmetic.
BEARSSL_CFLAGS = -std=c11 -Wall -Wextra $(addprefix -D,$(filter %=1,$(BEARSSL_HOST)))
# The pinned supplicant's SAE code, built on the host against the BearSSL hostap backend.
# The path comes from the SDK resolver (extracted archive or .sdk/ checkout), queried once
# and only by the targets that use it.
HOSTAP_QUERY = $(eval HOSTAP_QUERY := $(shell PYTHONPATH=tools $(PYTHON) -c 'from newmota.host import load_sdk_version; s = load_sdk_version("esp-idf"); print(s.source / "components", s.mode)'))$(HOSTAP_QUERY)
HOSTAP_IDF = $(word 1,$(HOSTAP_QUERY))
HOSTAP_MODE = $(word 2,$(HOSTAP_QUERY))
HOSTAP = $(HOSTAP_IDF)/wpa_supplicant
HOSTAP_SRC = $(addprefix $(HOSTAP)/src/,common/sae.c common/dragonfly.c utils/common.c \
	utils/wpabuf.c utils/wpa_debug.c crypto/sha256.c crypto/sha256-kdf.c crypto/sha256-prf.c \
	crypto/sha1.c crypto/sha1-pbkdf2.c crypto/md5.c crypto/aes-wrap.c crypto/aes-unwrap.c \
	crypto/aes-omac1.c crypto/aes-siv.c crypto/aes-ctr.c crypto/dh_groups.c)
HOSTAP_BACKEND := src/platform/crypto/hostap_sae_crypto.c src/platform/crypto/hostap_symmetric_bearssl.c
HOSTAP_SDK_INC = $(addprefix $(HOSTAP)/,src src/utils src/crypto port/include include \
	esp_supplicant/include esp_supplicant/src) $(addprefix $(HOSTAP_IDF)/,esp_wifi/include \
	esp_wifi/include/local esp_event/include esp_netif/include \
	esp_wifi/wifi_apps/roaming_app/include esp_hw_support/include)
HOSTAP_DEFS := -std=gnu11 -fsanitize=address,undefined -DESP_PLATFORM -DESP_SUPPLICANT \
	-DCONFIG_WPA3_SAE -DCONFIG_SAE_H2E -DCONFIG_SAE -DCONFIG_ECC -DCONFIG_SHA256 \
	-DCONFIG_CRYPTO_INTERNAL -DCONFIG_NO_STDOUT_DEBUG -DBR_LOMUL=1
HOSTAP_CFLAGS = $(HOSTAP_DEFS) -Itools/tests/crypto/hostap $(addprefix -I,$(HOSTAP_SDK_INC)) \
	-I$(BEARSSL_ROOT)/src -I$(BEARSSL_ROOT)/extensions
CRYPTO_KAT_HDR := tools/tests/crypto/crypto_kat.h
CRYPTO_KAT_SRC := tools/tests/crypto/crypto_kat_main.cpp \
	tools/tests/crypto/crypto_hash_kat.cpp \
	tools/tests/crypto/crypto_sym_kat.cpp \
	tools/tests/crypto/crypto_ec_kat.cpp \
	tools/tests/crypto/crypto_extension_kat.cpp

ifneq ($(strip $(SDK_PYTHON)),)
export NEWMOTA_SETUP_PYTHON := $(SDK_PYTHON)
endif

.PHONY: setup sdk-check sdk-checkout sdk-fetch list config validate-catalog build test test-host test-crypto test-tfl all clangd format-cpp format-check-cpp probe backup flash flash-monitor update flash-only flash-only-monitor monitor clean help $(ENV_TARGETS) $(BOARD_ONLY_TARGETS)

# Python environment and ESP-IDF sources (the catalog reads ESP chip data from them);
# PLATFORM or ENV also installs that platform's SDKs and toolchains.
setup:
	@if [ -z "$(UV)" ]; then echo "uv not found — install it from https://docs.astral.sh/uv/"; exit 1; fi
	@uv sync --locked
	@$(NEWMOTA) setup \
		$(if $(PLATFORM),--platform $(PLATFORM),) \
		$(if $(ENV),--env $(ENV),) \
		$(if $(DRY_RUN),--dry-run,)

sdk-check:
	@$(NEWMOTA) sdk-check $(SDK)

sdk-checkout:
	@test -n "$(SDK)" || { echo "usage: make sdk-checkout SDK=<esp-idf|esp-idf-v6.1|bouffalo|beken|amebad|pico-sdk|armino>"; exit 2; }
	@$(NEWMOTA) sdk-checkout $(SDK) $(if $(DRY_RUN),--dry-run,)

sdk-fetch:
	@$(NEWMOTA) sdk-fetch $(SDK) $(if $(DRY_RUN),--dry-run,)

list:
	@$(NEWMOTA) list

config:
	@$(PYTHON) tools/menuconfig.py $(if $(ENV),--env $(ENV),)

validate-catalog:
	@$(NEWMOTA) validate

build:
	@$(NEWMOTA) build $(if $(BOARD),--board $(BOARD),$(if $(ENV),$(ENV),--all)) $(if $(JOBS),--jobs $(JOBS),)

test: validate-catalog test-host
	@$(NEWMOTA) build --matrix test $(if $(JOBS),--jobs $(JOBS),)

# Host tests cover only pure logic whose failure could brick a device or corrupt
# persistent data without a visible runtime symptom: flash/image/OTA bounds, settings
# layout, update sessions, and MQTT wire parsing. The native matrix covers the rest.
# jpeg-fill-bytes guards the one local change to the vendored JPEGDEC. camera-h264 guards the frame
# order, where a mistake only shows as a broken picture now and then. web-backup unpacks backups with
# the system's tar and restores their settings, as a mistake shows only when a backup is needed.
COMMA := ,
HOST_TEST_FLAGS := -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Werror
HOST_APP_INC := -Isrc/app -Isrc/app/include -Isrc/platform/include
COREMQTT := src/third_party/coremqtt/v2.3.1
JPEGDEC := src/third_party/jpegdec
HOST_JPEGDEC_INC := -isystem $(JPEGDEC)/src -isystem $(JPEGDEC)/port/arduino
TFLM := src/third_party/tflite_micro
TFLM_SRC = $(shell find $(TFLM)/tensorflow $(TFLM)/signal -name '*.cc' ! -path '*/esp_nn/*' ! -path '*/cmsis_nn/*')
HOST_TFLM_FLAGS := -DTF_LITE_STATIC_MEMORY -DTF_LITE_DISABLE_X86_NEON \
	-DFLATBUFFERS_LOCALE_INDEPENDENT=0 -DFLATBUFFERS_PREFER_PRINTF=1 \
	-isystem $(TFLM) -isystem $(TFLM)/third_party/flatbuffers/include
# The ESP firmware's LittleFS configuration; it is the strictest, as it compiles out malloc.
HOST_LFS_DEFS := -DLFS_MULTIVERSION -DLFS_NO_DEBUG -DLFS_NO_ERROR -DLFS_NO_MALLOC -DLFS_NO_WARN
host_test = $(HOST_CXX) $(HOST_TEST_FLAGS) $(2) -o build/host/$(1)-test && build/host/$(1)-test

test-host:
	@mkdir -p build/host
	@$(call host_test,energy-storage,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) -Itools/tests/hardware src/app/services/energy/energy_storage.cpp src/app/services/energy/energy_types.cpp src/app/services/energy/energy_accounting.cpp src/app/support/text.cpp src/app/support/crc32_portable.cpp tools/tests/energy_storage.cpp)
	@$(call host_test,ntp-packet,-Isrc/app -Isrc/platform/include src/platform/ntp_packet.cpp tools/tests/ntp_packet.cpp)
	@$(call host_test,rtc-calendar,-Isrc/app tools/tests/rtc_calendar.cpp)
	@$(call host_test,ubx-time,-Isrc/app src/app/drivers/gps/ubx_protocol.cpp tools/tests/ubx_time.cpp)
	@$(call host_test,esp-tasmota-settings,-Isrc/app tools/tests/esp_tasmota_settings.cpp src/app/services/migration/tasmota_settings.cpp)
	@$(call host_test,update-session,$(HOST_APP_INC) src/app/core/update/update_session.cpp tools/tests/update_session.cpp)
	@$(call host_test,pico-picobin-image,-Isrc/platform/pico-sdk tools/tests/pico_picobin_image.cpp)
	@$(call host_test,pico-rp2040-image,-Isrc/platform/pico-sdk tools/tests/pico_rp2040_image.cpp)
	@$(call host_test,flash-capacity,-Isrc/platform/include tools/tests/flash_capacity.cpp)
	@$(call host_test,amebad-image-size,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Isrc/platform/amebad tools/tests/amebad_image_size.cpp)
	@$(call host_test,pico-ble-bond,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Isrc/platform/pico-sdk tools/tests/pico_ble_bond.cpp)
	@$(call host_test,amebad-ble-bond,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Isrc/platform/amebad tools/tests/amebad_ble_bond.cpp)
	@$(call host_test,matter-wire,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Isrc/app src/app/services/matter/matter_wire.cpp src/app/services/matter/matter_dns_sd.cpp src/app/services/matter/matter_btp.cpp src/app/services/matter/matter_cert.cpp src/app/support/number.cpp tools/tests/matter_wire.cpp)
	@$(HOST_CC) -std=c11 -fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Wall -Wextra -Wno-sign-compare -I$(BEARSSL_ROOT)/src -c $(BEARSSL_ROOT)/src/x509/x509_decoder.c -o build/host/x509-decoder.o
	@$(call host_test,matter-x509,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -Isrc/app -isystem $(BEARSSL_ROOT)/src src/app/services/matter/matter_x509.cpp tools/tests/matter_x509.cpp build/host/x509-decoder.o)
	@$(call host_test,critical-settings,-DNEWMOTA_CRITICAL_SETTINGS_STORE=1 $(HOST_APP_INC) -Itools/tests/hardware src/app/core/hardware/hardware.cpp src/app/services/settings/settings.cpp src/app/core/storage/record_file.cpp src/app/services/mqtt/mqtt_settings.cpp src/app/support/crc32_portable.cpp tools/tests/critical_settings.cpp)
	@$(call host_test,boot-counter,$(HOST_APP_INC) -Itools/tests/hardware src/app/core/system/boot_counter.cpp src/app/core/storage/record_file.cpp src/app/support/crc32_portable.cpp tools/tests/boot_counter.cpp)
	@$(call host_test,led-strip-power,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) src/platform/led_strip_encoding.cpp tools/tests/led_strip_power.cpp)
	@$(call host_test,led-strip-service,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) -Itools/tests/hardware src/platform/led_strip_encoding.cpp src/app/drivers/led_strip/led_strip_service.cpp tools/tests/led_strip_service.cpp)
	@$(call host_test,camera-h264,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) tools/tests/camera_h264.cpp)
	@$(call host_test,mqtt-wire,$(HOST_APP_INC) src/app/services/mqtt/mqtt_wire.cpp tools/tests/mqtt_wire.cpp)
	@$(HOST_CC) -std=c11 -DMQTT_DO_NOT_USE_CUSTOM_CONFIG=1 -Wall -Wextra -Wconversion -Werror \
		-I$(COREMQTT)/include -I$(COREMQTT)/interface \
		-c $(COREMQTT)/core_mqtt_serializer.c -o build/host/core-mqtt-serializer.o
	@$(HOST_CC) -std=c99 $(HOST_LFS_DEFS) -c src/third_party/littlefs/lfs.c -o build/host/lfs.o
	@$(HOST_CC) -std=c99 $(HOST_LFS_DEFS) -c src/third_party/littlefs/lfs_util.c -o build/host/lfs-util.o
	@$(HOST_CC) -std=c99 -DTAMP_LAZY_MATCHING=0 -Isrc/app -Isrc/third_party -c src/app/support/tamp.c -o build/host/tamp.o
	@$(HOST_CC) -std=c99 -w -DTAMP_LAZY_MATCHING=0 -c src/third_party/tamp/compressor.c -o build/host/tamp-compressor.o
	@$(call host_test,berry-file-port,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_LFS_DEFS) -DTAMP_LAZY_MATCHING=0 $(HOST_APP_INC) -Itools/tests/berry -isystem src/third_party/littlefs -isystem src/third_party -Isrc/third_party/berry/src -Isrc/third_party/berry/default src/app/core/storage/filesystem.cpp src/app/services/berry/berry_port.cpp tools/tests/berry_file_port.cpp build/host/lfs.o build/host/lfs-util.o build/host/tamp.o build/host/tamp-compressor.o)
	@$(call host_test,record-file,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_LFS_DEFS) -DNEWMOTA_FILESYSTEM_ENABLED=1 $(HOST_APP_INC) -Itools/tests/hardware -isystem src/third_party/littlefs src/app/core/storage/filesystem.cpp src/app/core/storage/record_file.cpp src/app/support/crc32_portable.cpp tools/tests/record_file.cpp build/host/lfs.o build/host/lfs-util.o)
	@$(call host_test,energy-records,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -fno-access-control -Wno-conversion $(HOST_LFS_DEFS) -DNEWMOTA_FILESYSTEM_ENABLED=1 -Itools/tests/energy $(HOST_APP_INC) -Itools/tests/hardware -isystem src/third_party/littlefs src/app/services/energy/energy_service.cpp src/app/services/energy/energy_storage.cpp src/app/services/energy/energy_types.cpp src/app/services/energy/energy_accounting.cpp src/app/core/storage/filesystem.cpp src/app/core/storage/record_file.cpp src/app/support/text.cpp src/app/support/crc32_portable.cpp tools/tests/energy_records.cpp build/host/lfs.o build/host/lfs-util.o)
	@$(call host_test,energy-live-daily,-DUSE_ENERGY_LIVE_DAILY=1 -fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer -fno-access-control -Wno-conversion $(HOST_LFS_DEFS) -DNEWMOTA_FILESYSTEM_ENABLED=1 -Itools/tests/energy $(HOST_APP_INC) -Itools/tests/hardware -isystem src/third_party/littlefs src/app/services/energy/energy_service.cpp src/app/services/energy/energy_live_daily.cpp src/app/services/energy/energy_storage.cpp src/app/services/energy/energy_types.cpp src/app/services/energy/energy_accounting.cpp src/app/core/storage/filesystem.cpp src/app/core/storage/record_file.cpp src/app/support/text.cpp src/app/support/crc32_portable.cpp tools/tests/energy_records.cpp build/host/lfs.o build/host/lfs-util.o)
	@rm -rf build/host/web-backup && mkdir -p build/host/web-backup
	@$(call host_test,web-backup,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_LFS_DEFS) -DNEWMOTA_FILESYSTEM_ENABLED=1 $(HOST_APP_INC) -Itools/tests/hardware -isystem src/third_party/littlefs src/app/services/web/backup.cpp src/app/services/settings/settings.cpp src/app/services/mqtt/mqtt_settings.cpp src/app/core/hardware/hardware.cpp src/app/core/storage/filesystem.cpp src/app/core/storage/record_file.cpp src/app/support/crc32_portable.cpp src/platform/web_response.cpp tools/tests/web_backup.cpp build/host/lfs.o build/host/lfs-util.o) build/host/web-backup
	@$(call host_test,mqtt-codec,$(HOST_APP_INC) -I$(COREMQTT)/include -I$(COREMQTT)/interface -Itools/tests/mqtt src/app/services/mqtt/mqtt_wire.cpp src/app/services/mqtt/mqtt_codec.cpp tools/tests/mqtt_codec.cpp build/host/core-mqtt-serializer.o)
	@$(HOST_CXX) -std=c++17 -w $(HOST_JPEGDEC_INC) -c $(JPEGDEC)/src/JPEGDEC.cpp -o build/host/jpegdec.o
	@$(call host_test,jpeg-fill-bytes,$(HOST_JPEGDEC_INC) tools/tests/jpeg_fill_bytes.cpp build/host/jpegdec.o)
	@PYTHONPATH=tools $(PYTHON) -m unittest discover -s tools/tests -p 'test_*.py'

# Opt-in TFL checks; run after changing the TFL module or importing TensorFlow Lite Micro. A failure
# would only show as worse recognition or a crash while loading a model. tfl-features compares the
# speech features with Edge Impulse's. tfl-stream covers the order and overlap of the microphone's
# slices. tfl-model guards the arena class that keeps TensorFlow Lite Micro from crashing in a small
# arena; the interpreter compiles once, about 20 s.
test-tfl:
	@mkdir -p build/host
	@$(call host_test,tfl-features,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) -Itools/tests/hardware src/app/services/berry/modules/tfl/feature_extractor.cpp tools/tests/tfl_features.cpp)
	@$(call host_test,tfl-stream,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) tools/tests/tfl_stream.cpp)
	@$(MAKE) --no-print-directory build/host/tflite_micro.a
	@$(call host_test,tfl-model,-fsanitize=address$(COMMA)undefined -fno-omit-frame-pointer $(HOST_APP_INC) $(HOST_TFLM_FLAGS) src/app/services/berry/modules/tfl/tfl_model.cpp tools/tests/tfl_model.cpp build/host/tflite_micro.a) tools/tests/tfl_sine.tflite

build/host/tflite_micro.a: $(TFLM)/README.md
	@mkdir -p build/host/tflite_micro
	@cd build/host/tflite_micro && $(HOST_CXX) -std=c++17 -O1 -w -fno-exceptions -fno-rtti -c \
		$(subst -isystem ,-isystem $(CURDIR)/,$(HOST_TFLM_FLAGS)) $(addprefix $(CURDIR)/,$(TFLM_SRC))
	@$(AR) rcs $@ build/host/tflite_micro/*.o

# Opt-in BearSSL checks; run after changing the crypto import or its extensions.
test-crypto:
	@mkdir -p build/host
	@$(MAKE) --no-print-directory build/host/crypto-primitives-test build/host/web-tls-server \
		build/host/tls-client-test build/host/tls-trust-anchors-test \
		build/host/camera-webrtc-test build/host/matter-stack-test
	@build/host/crypto-primitives-test
	@build/host/matter-stack-test
	@if [ -f $(HOSTAP)/src/common/sae.c ]; then \
		$(MAKE) --no-print-directory build/host/hostap-sae-test build/host/hostap-bignum-fuzz \
			build/host/hostap-hash-test && \
		build/host/hostap-sae-test 200 && build/host/hostap-hash-test; \
	elif [ "$(HOSTAP_MODE)" = archive ]; then \
		echo "hostap SAE test: $(HOSTAP) is missing from the ESP-IDF archive" >&2; exit 1; \
	else echo "hostap SAE test: skipped (no $(HOSTAP))"; fi
	@set -- $(WEB_ESP_SDKS); for version in 5.5 6.1; do \
		if [ -f $$1/esp_http_server/src/httpd_main.c ]; then \
			$(MAKE) --no-print-directory build/host/web-esp-server-$$version || exit 1; \
		else \
			rm -f build/host/web-esp-server-$$version; \
			echo "ESP web server test: skipped (no $$1)"; \
		fi; shift; done
	@PYTHONPATH=tools $(PYTHON) -m unittest discover -s tools/tests/crypto -p 'test_*.py'

# Rebuild this small host baseline each invocation so headers, compiler flags,
# and source selection/removal cannot leave stale objects or a stale executable.
.PHONY: force-crypto-host
force-crypto-host:

build/host/crypto/%.o: src/%.c force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CC) $(BEARSSL_CFLAGS) -I $(BEARSSL_ROOT)/src -Isrc/third_party/bearssl/extensions -c $< -o $@

# Vendored hostap sources build with -w; the backend keeps the project's warning set and is
# compiled once for both drivers.
HOSTAP_BACKEND_OBJ := $(patsubst src/platform/crypto/%.c,build/host/hostap/%.o,$(HOSTAP_BACKEND))

build/host/hostap/%.o: src/platform/crypto/%.c force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CC) $(HOSTAP_DEFS) -Wall -Wextra -Wconversion -Werror -isystem tools/tests/crypto/hostap \
		$(addprefix -isystem ,$(HOSTAP_SDK_INC)) -I$(BEARSSL_ROOT)/src -I$(BEARSSL_ROOT)/extensions \
		-Isrc/platform/include -c $< -o $@

build/host/hostap-sae-test: tools/tests/crypto/hostap_sae_test.c $(HOSTAP_BACKEND_OBJ) $(BEARSSL_OBJ) force-crypto-host
	@$(HOST_CC) $(HOSTAP_CFLAGS) -w $(HOSTAP_SRC) $< $(HOSTAP_BACKEND_OBJ) $(BEARSSL_OBJ) -o $@

# The Beken-only hash backend; hostap's own md5.c/sha1.c would define the same symbols.
build/host/hostap-hash-test: tools/tests/crypto/hostap_hash_test.c build/host/hostap/hostap_hash_bearssl.o $(BEARSSL_OBJ) force-crypto-host
	@$(HOST_CC) $(HOSTAP_CFLAGS) -w $< build/host/hostap/hostap_hash_bearssl.o $(BEARSSL_OBJ) -o $@

build/host/hostap-bignum-fuzz: tools/tests/crypto/hostap_bignum_fuzz.c build/host/hostap/hostap_sae_crypto.o $(BEARSSL_OBJ) force-crypto-host
	@$(HOST_CC) $(HOSTAP_CFLAGS) -w $< $(HOSTAP)/src/utils/wpabuf.c build/host/hostap/hostap_sae_crypto.o \
		$(BEARSSL_OBJ) -o $@

build/host/crypto-primitives-test: $(BEARSSL_OBJ) $(CRYPTO_KAT_SRC) $(CRYPTO_KAT_HDR) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) -std=c++17 -fno-exceptions -fno-rtti \
		-Wall -Wextra -Wconversion -Werror \
		-I $(BEARSSL_ROOT)/src -Isrc/third_party/bearssl/extensions -Itools/tests/crypto \
		$(CRYPTO_KAT_SRC) \
		$(BEARSSL_OBJ) \
		-o $@

# The real HTTPS server code on POSIX sockets; test_web_tls_server.py connects to it.
WEB_TLS_SRC := src/platform/web_tls_socket.cpp src/app/services/web/web_tls_certificate.cpp \
	tools/tests/crypto/web_tls_server.cpp

build/host/web-tls-server: $(BEARSSL_OBJ) $(WEB_TLS_SRC) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Itools/tests/crypto/web_tls $(HOST_APP_INC) -I$(BEARSSL_ROOT)/src \
		-I$(BEARSSL_ROOT)/extensions $(WEB_TLS_SRC) $(BEARSSL_OBJ) -o $@

# The real TLS client on POSIX sockets; test_tls_client.py serves it.
TLS_CLIENT_SRC := src/platform/tls_client.cpp tools/tests/crypto/tls_client_test.cpp

build/host/tls-client-test: $(BEARSSL_OBJ) $(TLS_CLIENT_SRC) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Isrc/platform -Isrc/platform/include -Isrc/app/include -I$(BEARSSL_ROOT)/src $(TLS_CLIENT_SRC) $(BEARSSL_OBJ) -o $@

# The camera's real WebRTC session on POSIX sockets; test_camera_webrtc.py views it.
CAMERA_WEBRTC_SRC := src/platform/lwip/camera_webrtc.cpp src/app/support/crc32_portable.cpp \
	src/app/support/number.cpp tools/tests/crypto/camera_webrtc_test.cpp

build/host/camera-webrtc-test: $(BEARSSL_OBJ) $(CAMERA_WEBRTC_SRC) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) -DUSE_AUDIO_OPUS=1 -fsanitize=address,undefined \
		-fno-omit-frame-pointer -Itools/tests/crypto/webrtc -Itools/tests/hardware $(HOST_APP_INC) \
		-I$(BEARSSL_ROOT)/src $(CAMERA_WEBRTC_SRC) $(BEARSSL_OBJ) -o $@

# Matter's sessions and TCP connections with a peer that fails, over a stand-in for lwIP.
MATTER_STACK_SRC := src/app/services/matter/matter_stack.cpp src/app/services/matter/matter_wire.cpp \
	src/app/services/matter/matter_dns_sd.cpp src/app/support/number.cpp src/platform/lwip/matter_tcp.cpp \
	tools/tests/crypto/matter_stack_test.cpp

build/host/matter-stack-test: $(BEARSSL_OBJ) $(MATTER_STACK_SRC) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Itools/tests/crypto/matter $(HOST_APP_INC) -I$(BEARSSL_ROOT)/src $(MATTER_STACK_SRC) \
		$(BEARSSL_OBJ) -o $@

# The firmware's trust anchor table, which the TLS client test replaces.
TLS_ANCHORS_SRC := src/platform/tls_trust_anchors.cpp tools/tests/crypto/tls_trust_anchors_test.cpp

build/host/tls-trust-anchors-test: $(BEARSSL_OBJ) $(TLS_ANCHORS_SRC) force-crypto-host
	@mkdir -p $(dir $@)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Isrc/platform -I$(BEARSSL_ROOT)/src $(TLS_ANCHORS_SRC) $(BEARSSL_OBJ) -o $@

# The ESP web adapter on the real esp_http_server of ESP-IDF 5.5 and 6.1, for the same test.
WEB_ESP_SRC := src/platform/esp-idf/web.cpp src/platform/web_tls_socket.cpp src/platform/web_response.cpp \
	src/app/services/web/web_tls_certificate.cpp tools/tests/crypto/web_esp_server.cpp
WEB_ESP_SDKS = $(eval WEB_ESP_SDKS := $(shell PYTHONPATH=tools $(PYTHON) -c 'from newmota.host import load_sdk_version; print(*(load_sdk_version(k).source / "components" for k in ("esp-idf", "esp-idf-v6.1")))'))$(WEB_ESP_SDKS)
WEB_ESP_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -I$(CURDIR)/tools/tests/crypto/esp_httpd \
	$(addprefix -isystem $(WEB_ESP_IDF)/,esp_http_server/include esp_http_server/src esp_http_server/src/util \
	esp_http_server/src/port/esp32 http_parser esp_common/include esp_event/include)

build/host/web-esp-server-5.5: WEB_ESP_IDF = $(word 1,$(WEB_ESP_SDKS))
build/host/web-esp-server-6.1: WEB_ESP_IDF = $(word 2,$(WEB_ESP_SDKS))
build/host/web-esp-server-%: $(BEARSSL_OBJ) $(WEB_ESP_SRC) force-crypto-host
	@mkdir -p $@.objects
	@cd $@.objects && $(HOST_CC) -std=gnu11 -w $(WEB_ESP_FLAGS) \
		-Dbind=test_bind -Dsendto=test_sendto -c \
		$(addprefix $(WEB_ESP_IDF)/,$(addprefix esp_http_server/src/,httpd_main.c httpd_parse.c httpd_sess.c \
		httpd_txrx.c httpd_uri.c util/ctrl_sock.c) http_parser/http_parser.c)
	@$(HOST_CXX) $(HOST_TEST_FLAGS) $(WEB_ESP_FLAGS) -Itools/tests/crypto/web_tls $(HOST_APP_INC) \
		-I$(BEARSSL_ROOT)/src -I$(BEARSSL_ROOT)/extensions $(WEB_ESP_SRC) $(BEARSSL_OBJ) \
		$@.objects/*.o -o $@

all:
	@$(NEWMOTA) build --all $(if $(JOBS),--jobs $(JOBS),)

clangd:
	@test -n "$(ENV)" || { echo "ENV is required: make clangd ENV=<environment>"; exit 2; }
	@$(NEWMOTA) clangd "$(ENV)" $(if $(JOBS),--jobs $(JOBS),)

format-cpp:
	@test -n "$(UV)" || { echo "uv is required; see https://docs.astral.sh/uv/"; exit 2; }
	@$(UV) run --locked --extra dev python tools/format_cpp.py --write

format-check-cpp:
	@test -n "$(UV)" || { echo "uv is required; see https://docs.astral.sh/uv/"; exit 2; }
	@$(UV) run --locked --extra dev python tools/format_cpp.py --check

probe:
	@test -n "$(ENV)" || { echo "ENV is required: make probe ENV=<environment> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) probe "$(ENV)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),)

backup:
	@test -n "$(ENV)" || { echo "ENV is required: make backup ENV=<environment> OUTPUT=<file> [PORT=<port>]"; exit 2; }
	@test -n "$(OUTPUT)" || { echo "OUTPUT is required: make backup ENV=<environment> OUTPUT=<file> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) backup "$(ENV)" --output "$(OUTPUT)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),)

flash flash-monitor:
	@test -n "$(ENV)" || { echo "ENV is required: make $@ ENV=<environment> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) $@ "$(ENV)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),) $(if $(MONITOR_PORT),--monitor-port "$(MONITOR_PORT)",) $(if $(MONITOR_BAUD),--monitor-baud $(MONITOR_BAUD),) $(if $(JOBS),--jobs $(JOBS),)

update:
	@test -n "$(ENV)" || { echo "ENV is required: make update ENV=<environment> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) update "$(ENV)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),) $(if $(JOBS),--jobs $(JOBS),)

flash-only flash-only-monitor:
	@test -n "$(PACKAGE)" || { echo "PACKAGE is required: make $@ PACKAGE=<manifest.json|factory.zip> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) $@ --package "$(PACKAGE)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),) $(if $(MONITOR_PORT),--monitor-port "$(MONITOR_PORT)",) $(if $(MONITOR_BAUD),--monitor-baud $(MONITOR_BAUD),)

monitor:
	@test -n "$(ENV)" || { echo "ENV is required: make monitor ENV=<environment> [PORT=<port>]"; exit 2; }
	@$(NEWMOTA) monitor "$(ENV)" $(if $(PORT),--port "$(PORT)",) $(if $(BAUD),--baud $(BAUD),)

$(ENV_TARGETS):
	@$(NEWMOTA) build $@ $(if $(JOBS),--jobs $(JOBS),)

$(BOARD_ONLY_TARGETS):
	@$(NEWMOTA) build --board $@ $(if $(JOBS),--jobs $(JOBS),)

clean:
	@rm -rf build
	@rm -rf .cache/clangd
	@rm -f compile_commands.json compile_commands.json.tmp
	@echo "Cleaned build/"

help:
	@echo "Newmota project commands"
	@echo "  make setup                         # Python environment and ESP-IDF sources (run first)"
	@echo "  make setup PLATFORM=esp            # install ESP-IDF tools for all ESP envs"
	@echo "  make setup PLATFORM=bouffalo       # install Bouffalo SDK and toolchain"
	@echo "  make setup PLATFORM=beken          # install Beken SDKs (BDK, Armino) and toolchain"
	@echo "  make setup PLATFORM=amebad         # install Realtek AmebaD SDK and toolchain"
	@echo "  make setup PLATFORM=pico           # install Pico SDK, Arm toolchain, and picotool"
	@echo "  make setup PLATFORM=all            # set up all five platforms"
	@echo "  make setup ENV=esp32c2-2m          # install only the tools needed by one env"
	@echo "  make setup ... SDK_PYTHON=/path    # override the host Python used by SDK installers"
	@echo "  make sdk-check                     # verify installed SDKs against config/sdk/*.toml"
	@echo "  make sdk-fetch                     # download every pinned SDK archive (offline use)"
	@echo "  make sdk-checkout SDK=bouffalo     # git checkout in .sdk/ for SDK patch work"
	@echo "  make list                          # list supported and personal environments"
	@echo "  make config                        # configure a user build, then build, flash, update, or monitor it"
	@echo "  make validate-catalog              # validate config (fetches missing SDK sources)"
	@echo "  make <environment-or-board>        # lazily set up and build one target"
	@echo "  make build ENV=<environment>       # equivalent explicit form"
	@echo "  make build ENV=bw16-2m VERBOSE=1  # show native SDK build commands"
	@echo "  make build SDK_LOG_LEVEL=none      # omit SDK logging for size measurement"
	@echo "  make build BOARD=<board>           # build any catalog board on demand"
	@echo "  make test                          # build the fast checked-in test matrix"
	@echo "  make test-host                     # run the small host-side safety tests"
	@echo "  make test-crypto                   # run opt-in BearSSL checks"
	@echo "  make test-tfl                      # run opt-in TensorFlow Lite checks"
	@echo "  make all                           # build every checked-in environment"
	@echo "  make all JOBS=<n>                  # override the all-core default"
	@echo "  make clangd ENV=<environment>      # index one real cross-compiled target"
	@echo "  make format-cpp                    # format first-party C/C++ sources"
	@echo "  make format-check-cpp              # check first-party C/C++ formatting"
	@echo "  make probe ENV=<env> [PORT=<port>] # identify chip, security state, and flash size"
	@echo "  make backup ENV=<env> OUTPUT=<file> [PORT=<port>] # read a complete private backup"
	@echo "  make flash ENV=<env> [PORT=<port>] # select port, build, probe, and flash"
	@echo "  make flash-monitor ENV=<env> [PORT=<port>] # build, flash, and monitor"
	@echo "  make update ENV=<env> [PORT=<port>] # build and write only the app partition"
	@echo "  make flash-only PACKAGE=<manifest.json|factory.zip> [PORT=<port>] # flash without compiling"
	@echo "  make flash-only-monitor PACKAGE=<manifest.json|factory.zip> [PORT=<port>] # flash and monitor"
	@echo "  make monitor ENV=<env> [PORT=<port>] # open the platform serial monitor"
	@echo "  make clean                         # remove generated build output"
	@echo ""
	@echo "Environments: $(ENV_TARGETS)"
