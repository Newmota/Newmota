"""Armino SDK setup and native build adapter for the two BK7258 images."""

from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from collections.abc import Mapping
from dataclasses import replace
from pathlib import Path
from typing import Any

from newmota.berry import generate_berry
from newmota.config import BUILD_CONFIG_DIR, SDK_LOG_LEVEL_VALUES
from newmota.features import CMSIS_DSP_SANOTTS_SOURCES
from newmota.host import (
    SdkVersion,
    SdkVersionError,
    arm_none_eabi_toolchain,
    check_sdk_version,
    copy_if_changed,
    cross_build_environment,
    display_path,
    ensure_sdk_files,
    ensure_sdk_source,
    find_ccache,
    install_arm_none_eabi_toolchain,
    load_sdk_version,
    make_owner_writable,
    ninja_status,
    run,
    run_build,
    verbose_build_enabled,
    verify_toolchain,
    write_if_changed,
)
from newmota.i18n import generate_beken_web_assets
from newmota.model import (
    ROOT,
    ApplicationUpdate,
    Artifact,
    BoardDefinition,
    BuildContext,
    BuildError,
    Environment,
    MemoryUsage,
    NativeConfigSpec,
    PackageResult,
    PlatformAdapter,
    SetupUnavailable,
)
from newmota.package import LayoutFacts
from newmota.platforms.beken.armino.images import (
    load_ota_keys,
    ota_compatibility_tag,
    ota_update_config,
    package_armino,
    partition_table,
    resolve_layout,
    tag_ota_image,
    validate_images,
)
from newmota.sizes import application_update, check_slot_fit, linker_ram_usage

NATIVE_SOURCE = ROOT / "src" / "platform" / "beken" / "armino"


def setup_issue(_chips: list[str]) -> str | None:
    try:
        check_sdk_version("armino")
        destination = arm_none_eabi_toolchain()
        if not destination.is_dir():
            return f"missing Armino toolchain {destination}"
        verify_toolchain(destination, "arm-none-eabi-")
    except (OSError, SdkVersionError, SetupUnavailable, subprocess.CalledProcessError) as error:
        return str(error)
    return None


def setup(_chips: list[str], dry_run: bool) -> None:
    version = load_sdk_version("armino")
    print(f"Armino SDK source:  {version.source}")
    print(f"Armino SDK version: {version.version} ({version.revision[:12]})")
    print(f"Armino tools:       {arm_none_eabi_toolchain()}")
    ensure_sdk_source("armino", dry_run)
    compiler = install_arm_none_eabi_toolchain(dry_run)
    print(f"Armino compiler:    {compiler}")


def _write_config(
    stock: Path, destination: Path, generated: Path, assignments: Mapping[str, str]
) -> None:
    """Lay assignments over one stock image configuration.

    The SDK build rewrites destination, so generated keeps what was written last and an
    unchanged configuration leaves the file and its timestamp alone.
    """

    pending = dict(assignments)

    def render(key: str) -> str:
        value = pending.pop(key)
        return f"# {key} is not set" if value == "n" else f"{key}={value}"

    lines = []
    for line in stock.read_text(encoding="utf-8").splitlines():
        match = re.match(r"(?:# )?(CONFIG_\w+)(?:=| is not set)", line)
        lines.append(render(match[1]) if match and match[1] in pending else line)
    lines.extend(render(key) for key in sorted(pending))
    content = "\n".join(lines) + "\n"
    if (
        destination.is_file()
        and generated.is_file()
        and generated.read_text(encoding="utf-8") == content
    ):
        return
    write_if_changed(destination, content)
    write_if_changed(generated, content)


def _linker_script(stock: Path, sections: Path) -> str:
    """Return the SDK's AP linker script with Newmota's sections before the unwind tables."""

    marker = "    .ARM.extab :"
    text = stock.read_text(encoding="utf-8")
    if text.count(marker) != 1:
        raise BuildError(f"{display_path(stock)}: expected one {marker.strip()} section")
    return text.replace(marker, sections.read_text(encoding="utf-8") + marker)


class ArminoAdapter(PlatformAdapter):
    native_config = NativeConfigSpec("beken", "defconfig")

    @classmethod
    def sdk_log_settings(cls, level: str) -> Mapping[str, Any]:
        """Set the numeric log threshold that both images share."""

        return {"CONFIG_LOG_LEVEL": SDK_LOG_LEVEL_VALUES[level]}

    @classmethod
    def board_native_settings(
        cls,
        environment: Environment,
        source: str,
        partition: Path | None = None,
    ) -> Mapping[str, Any]:
        del environment
        if partition is None or partition.suffix != ".toml":
            raise BuildError(f"{source}: Armino requires a TOML partition default")
        return {}

    @classmethod
    def resolve_layout(
        cls, environment: Environment, sdk: SdkVersion, work_dir: Path
    ) -> LayoutFacts | None:
        """Resolve the checked-in flash map into normalized layout facts."""

        return resolve_layout(environment, sdk, work_dir)

    def __init__(self, context: BuildContext) -> None:
        super().__init__(context)
        target = context.environment.sdk_target
        self.project = context.work_dir / "project"
        self.native = context.work_dir / "native"
        self.output = self.native / target / self.project.name
        # The SDK names the CP image after the chip and the AP image after chip and suffix.
        self.cp = self.output / target
        self.ap = self.output / f"{target}_ap"
        self.factory_image = self.output / "package" / "all-app.bin"
        self.packed_ota_image = self.output / "package" / "app_pack.rbl"
        self.ram_split = BUILD_CONFIG_DIR / "beken" / target / "ram_regions.csv"
        self.project_ram_split = self.project / "partitions" / target / self.ram_split.name
        self.ota_image = context.work_dir / "application.rbl"
        self.command: list[str] = []
        self.environment: dict[str, str] = {}

    def _layout(self) -> LayoutFacts:
        if self.context.layout is None:
            raise BuildError("Armino build requires its resolved layout facts")
        return self.context.layout

    def _component_settings(self) -> str:
        """Render the values that CMakeLists.txt of the AP component reads."""

        context = self.context
        layout = self._layout()
        filesystem = layout.region("filesystem")
        settings = {
            "ROOT": ROOT,
            "ENV": context.environment.name,
            "CHIP": context.environment.chip,
            "SDK_VERSION": context.sdk.version,
            "SDK_REVISION": context.sdk.revision,
            "VERSION": context.version,
            "BUILD_DATE": context.build_date,
            "BUILD_TIME": context.build_time,
            "FEATURE_DIR": context.features.header.parent,
            "HARDWARE_DIR": context.hardware.header.parent,
            "BERRY_GENERATED_DIR": context.work_dir / "generated" / "berry",
            "FLASH_BYTES": layout.flash_bytes,
            "APPLICATION_IMAGE_LIMIT": layout.region("application").image_budget,
            "FILESYSTEM_OFFSET": filesystem.offset,
            "FILESYSTEM_SIZE": filesystem.size,
        }
        return "".join(f'set(NEWMOTA_{name} "{value}")\n' for name, value in settings.items())

    def prepare(self) -> None:
        # CMakeCache.txt keeps SDK paths, so a checkout/archive switch needs a fresh tree.
        self.context.work_dir.mkdir(parents=True, exist_ok=True)
        sdk_marker = self.context.work_dir / "armino-sdk.json"
        sdk_identity = {
            "key": self.context.sdk.key,
            "revision": self.context.sdk.revision,
            "source": str(self.context.sdk.source.resolve()),
        }
        previous_sdk = None
        if sdk_marker.is_file():
            previous_sdk = json.loads(sdk_marker.read_text(encoding="utf-8"))
        if self.native.exists():
            if previous_sdk != sdk_identity:
                print("Discarding Armino build tree after SDK selection change.")
                shutil.rmtree(self.native)
            # The SDK's build does not renew its linker scripts for a new RAM split.
            elif self.context.native_config.changed or not (
                self.project_ram_split.is_file()
                and self.project_ram_split.read_bytes() == self.ram_split.read_bytes()
            ):
                print("Discarding stale Armino build tree after native config change.")
                shutil.rmtree(self.native)
        sdk_marker.write_text(json.dumps(sdk_identity, indent=2) + "\n", encoding="utf-8")
        self._prepare_project()

    def _prepare_project(self) -> None:
        """Generate the writable SDK project: Newmota's CP entry, AP component and memory maps."""

        target = self.context.environment.sdk_target
        stock = self.context.sdk.source / "projects" / "app"
        for relative in ("CMakeLists.txt", "pj_config.mk"):
            copy_if_changed(stock / relative, self.project / relative)
        for relative in ("cp/CMakeLists.txt", "cp/cp_main.c", "cp/secure_random.c"):
            copy_if_changed(NATIVE_SOURCE / relative, self.project / relative)
        copy_if_changed(NATIVE_SOURCE / "CMakeLists.txt", self.project / "ap" / "CMakeLists.txt")
        write_if_changed(self.project / "ap" / "newmota.cmake", self._component_settings())
        # A script of this name in the project replaces the SDK's own.
        script = f"{target}_ap_bsp.ld"
        write_if_changed(
            self.project / script,
            _linker_script(
                self.context.sdk.source / "ap/middleware/soc" / f"{target}_ap" / script,
                NATIVE_SOURCE / "init_array_sections.ld",
            ),
        )

        partitions = Path("partitions") / target
        copy_if_changed(self.ram_split, self.project_ram_split)
        write_if_changed(
            self.project / partitions / "auto_partitions.csv", partition_table(self._layout())
        )

        assignments = {key: str(value) for key, value in self.context.native_config.assignments}
        cp_settings = {
            "CONFIG_LOG_LEVEL": assignments["CONFIG_LOG_LEVEL"],
            # The check replaces every stored MAC address without Beken's prefix, such as Tuya's,
            # by a random one (cp/components/bk_system/mac.c).
            "CONFIG_BK_MAC_ADDR_CHECK": "n",
            # The console belongs to Newmota: cp_main.c passes the UART's input on to it.
            "CONFIG_AT": "n",
            "CONFIG_CLI": "n",
        }
        for image, name, settings in (
            ("ap", f"{target}_ap", assignments),
            ("cp", target, cp_settings),
        ):
            relative = Path(image) / "config" / name
            for path in sorted((stock / relative).iterdir()):
                if path.name != "config":
                    copy_if_changed(path, self.project / relative / path.name)
            _write_config(
                stock / relative / "config",
                self.project / relative / "config",
                self.context.work_dir / "config" / f"{image}.config",
                settings,
            )

    def configure(self) -> None:
        ninja = shutil.which("ninja")
        if ninja is None or shutil.which("cmake") is None:
            raise BuildError("the Armino SDK build needs cmake and ninja in PATH")
        # The SDK runs plain `ninja` and passes no options on, so a wrapper adds them.
        tools = self.context.work_dir / "tools"
        wrapper = tools / "ninja"
        options = ["-j", str(self.context.jobs), *(["-v"] if verbose_build_enabled() else [])]
        write_if_changed(wrapper, f'#!/bin/sh\nexec {shlex.join([ninja, *options])} "$@"\n')
        wrapper.chmod(0o755)

        self.environment = cross_build_environment()
        # The SDK sets its own module path; Newmota's tools must not shadow its modules.
        self.environment.pop("PYTHONPATH", None)
        self.environment.update(
            {
                "PATH": os.pathsep.join(
                    (str(tools), str(Path(sys.executable).parent), self.environment["PATH"])
                ),
                # The SDK tree is read-only.
                "PYTHONDONTWRITEBYTECODE": "1",
                # The SDK's CMake files ask for 3.5; CMake 4 deprecates versions below 3.10.
                "CMAKE_POLICY_VERSION_MINIMUM": "3.10",
                "ARMINO_CCACHE_ENABLE": "1" if find_ccache() else "0",
            }
        )
        self.command = [
            "make",
            "--no-print-directory",
            self.context.environment.sdk_target,
            f"PROJECT_DIR={self.project}",
            f"BUILD_DIR={self.native}",
            f"COMPILER_TOOLCHAIN_PATH={arm_none_eabi_toolchain() / 'bin'}",
            f"APP_VERSION={self.context.version}",
        ]

    def pre_build(self) -> None:
        generate_berry(self.context)
        generated = self.context.work_dir / "config"
        write_if_changed(
            generated / "newmota" / "platform" / "beken" / "update_config.h",
            ota_update_config(self.context.environment, self._layout()),
        )
        if self.context.features.enabled("USE_WEB"):
            generate_beken_web_assets(
                generated,
                dict(self.context.features.assignments),
                encoding="br" if self.context.features.enabled("USE_WEB_HTTPS") else "gzip",
            )

    def build(self) -> None:
        try:
            if verbose_build_enabled():
                run(self.command, cwd=self.context.sdk.source, environment=self.environment)
            else:
                run_build(
                    self.command,
                    label="Armino",
                    log=self.context.work_dir / "native-build.log",
                    cwd=self.context.sdk.source,
                    environment=self.environment,
                    status=ninja_status,
                )
            tag = ota_compatibility_tag(self.context.environment, self._layout())
            self.ota_image.write_bytes(tag_ota_image(self.packed_ota_image.read_bytes(), tag))
        finally:
            # The SDK copies directories of its read-only archive tree into the output; the next
            # build and `make clean` must be able to replace and remove them.
            make_owner_writable(self.native)

    def compilation_database(self) -> Path:
        """Build once if needed: the SDK configures, generates and compiles in one command."""

        database = self.ap / "compile_commands.json"
        if not database.is_file():
            self.build()
        return database

    def post_build(self) -> tuple[Artifact, ...]:
        layout = self._layout()
        for image, name in ((self.cp, "cp"), (self.ap, "application")):
            limit = layout.region(name).image_budget
            size = check_slot_fit(image / "app.bin", self.context.environment.name, name, limit)
            print(f"Armino {name} image: {size}/{limit} bytes")
        # The OTA image holds both code images, compressed.
        limit = layout.region("ota").size
        size = check_slot_fit(self.ota_image, self.context.environment.name, "ota", limit)
        print(f"Armino OTA image: {size}/{limit} bytes")
        return (
            *(
                Artifact(image / f"app.{suffix}", role)
                for image in (self.ap, self.cp)
                for suffix, role in (("elf", "debug"), ("map", "debug"), ("bin", "native"))
            ),
            Artifact(self.factory_image, "factory-image"),
            Artifact(self.ota_image, "ota-image"),
        )

    def ram_usage(self) -> tuple[MemoryUsage, ...]:
        # IRAM is the instruction-bus window of the same SRAM.
        return tuple(
            replace(
                linker_ram_usage(
                    image / "app.elf", image / "app.map", {"RAM": True, "IRAM": False}
                ),
                name=f"{name} ram",
            )
            for image, name in ((self.ap, "app"), (self.cp, "cp"))
        )

    def _validate_images(self) -> None:
        validate_images(
            self.factory_image.read_bytes(),
            self.ota_image.read_bytes(),
            (self.cp / "app.bin").read_bytes(),
            (self.ap / "app.bin").read_bytes(),
            self._layout(),
            load_ota_keys(self.context.environment),
        )

    def build_application(self) -> None:
        """Build everything: the OTA image holds both SDK images."""

        self.build()

    def application_update(self) -> ApplicationUpdate:
        """Describe the OTA image, which the bootloader installs over both code regions."""

        self._validate_images()
        ota = self._layout().region("ota")
        return application_update(self.ota_image, "Beken OTA", "ota", ota.offset, ota.size)

    def package(self) -> PackageResult:
        self._validate_images()
        return package_armino(self.context, self._layout(), self.factory_image, self.ota_image)


def native_requirements(
    environment: Environment, values: dict[str, bool], layout: LayoutFacts | None
) -> tuple[tuple[str, ...], tuple[str, ...], dict[str, str]]:
    """Translate common feature selection into this SDK's sources and settings."""

    if layout is None:
        raise BuildError(f"{environment.name}: Armino requires a flash layout")
    sources = [
        "app/core/storage/littlefs_crc.cpp",
        "app/support/crc32_portable.cpp",
        "platform/beken/armino/digital_gpio.cpp",
        "platform/beken/armino/entry.cpp",
        "platform/beken/armino/flash_access.cpp",
        "platform/beken/armino/libc_runtime.cpp",
        "platform/beken/armino/platform.cpp",
        "platform/beken/filesystem.cpp",
        "platform/beken/update_writer.cpp",
        "third_party/littlefs/lfs.c",
    ]
    if values.get("USE_PWM", False):
        sources.append("platform/beken/armino/pwm.cpp")
    if values.get("USE_DEEPSLEEP", False):
        sources.append("platform/beken/armino/deep_sleep.cpp")
    audio = values.get("USE_I2S", False)
    if any(
        values.get(name, False) for name in ("USE_MQTT", "USE_OTA_PULL", "USE_BERRY_WEBCLIENT")
    ) or (audio and values.get("USE_WIFI", False)):
        sources.append("platform/lwip/tcp_stream.cpp")
    if values.get("USE_AUDIO_SANOTTS", False):
        sources.extend(
            f"third_party/cmsis_dsp/Source/{source}" for source in CMSIS_DSP_SANOTTS_SOURCES
        )
    ble = values.get("USE_BLE", False)
    if ble:
        sources.append("platform/beken/armino/ble.cpp")
    webcam = values.get("USE_WEBCAM", False)
    if webcam:
        sources.extend(
            (
                "platform/beken/armino/camera.cpp",
                "platform/beken/armino/camera_capture.cpp",
                "platform/beken/armino/camera_h264.cpp",
                "platform/beken/armino/camera_web.cpp",
                "platform/beken/armino/camera_webrtc_port.cpp",
                "platform/lwip/camera_webrtc.cpp",
                "app/drivers/audio/audio_webrtc.cpp",
            )
        )
    if values.get("USE_WEB", False):
        sources.append("platform/beken/web.cpp")
    if ble or webcam or values.get("USE_WEB", False):
        # web_random(), BLE pairing and WebRTC read the same generator as TLS.
        sources.append("platform/beken/armino/crypto_random.cpp")
    if values.get("USE_WEB_HTTPS", False):
        sources.append("platform/web_tls_socket.cpp")
    # The SDK's I2S driver, its codec driver and the ring buffer that the I2S driver links.
    audio_settings = ("CONFIG_AUDIO", "CONFIG_AUDIO_RING_BUFF", "CONFIG_I2S")
    settings = dict.fromkeys(audio_settings, "y" if audio else "n")
    # The host library with the exchange with the controller, which the CP image always has.
    ble_settings = (
        "CONFIG_BLUETOOTH_AP",
        "CONFIG_BLUETOOTH_HOST_ONLY",
        "CONFIG_BLUETOOTH_SUPPORT_IPC",
        "CONFIG_BLE",
    )
    settings |= dict.fromkeys(ble_settings, "y" if ble else "n")
    # The camera's line buffer, the JPEG and the H.264 encoder.
    webcam_settings = ("CONFIG_YUV_BUF", "CONFIG_JPEGENC_HW", "CONFIG_H264")
    settings |= dict.fromkeys(webcam_settings, "y" if webcam else "n")
    if webcam:
        # The other levels overwrite the bit budget of WcQuality at every start of the encoder.
        settings["CONFIG_H264_QUALITY_LEVEL"] = "0"
    return tuple(sources), (), settings


def native_target_issue(board: BoardDefinition) -> str | None:
    """Check that the pinned SDK contains both images of the selected target."""

    sdk = ensure_sdk_files(load_sdk_version("armino"))
    target = board.chip.sdk_target
    for path in (
        sdk / "ap" / "middleware" / "soc" / f"{target}_ap",
        sdk / "cp" / "middleware" / "soc" / target,
    ):
        if not path.is_dir():
            return f"missing Armino target {display_path(path)}"
    return None


def board_issues(board: BoardDefinition) -> list[str]:
    """Additional native board constraints, beyond catalog and target validation."""

    del board
    return []
