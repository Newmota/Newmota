"""Host-side checks for ESP image compatibility metadata."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from newmota.model import ROOT
from newmota.package import PackageError
from newmota.platforms.esp.images import (
    ESP_CUSTOM_DESCRIPTOR,
    ESP_CUSTOM_DESCRIPTOR_APPLICATION,
    ESP_CUSTOM_DESCRIPTOR_MAGIC,
    ESP_CUSTOM_DESCRIPTOR_OFFSET,
    ESP_CUSTOM_DESCRIPTOR_SCHEMA,
    validate_esp_custom_descriptor,
    validate_esp_image_info,
)


def setUpModule() -> None:
    (ROOT / "build" / "host").mkdir(parents=True, exist_ok=True)


class EspImageCompatibilityTest(unittest.TestCase):
    def test_custom_descriptor_is_checked_against_resolved_target(self):
        compatibility = {
            "environment": "esp32c2-2m",
            "sdk_target": "esp32c2",
            "psram_bytes": 0,
        }
        payload = ESP_CUSTOM_DESCRIPTOR.pack(
            ESP_CUSTOM_DESCRIPTOR_MAGIC,
            ESP_CUSTOM_DESCRIPTOR_SCHEMA,
            ESP_CUSTOM_DESCRIPTOR.size,
            ESP_CUSTOM_DESCRIPTOR_APPLICATION,
            compatibility["environment"].encode().ljust(32, b"\0"),
            compatibility["sdk_target"].encode().ljust(16, b"\0"),
            compatibility["psram_bytes"],
        )
        with tempfile.TemporaryDirectory(dir=ROOT / "build" / "host") as temporary:
            image = Path(temporary) / "application.bin"
            image.write_bytes(b"\xff" * ESP_CUSTOM_DESCRIPTOR_OFFSET + payload)
            validate_esp_custom_descriptor(image, compatibility)
            with self.assertRaisesRegex(PackageError, "mismatched"):
                validate_esp_custom_descriptor(
                    image, {**compatibility, "environment": "esp32s3-4m"}
                )

    def test_esptool_report_requires_matching_chip_and_valid_checksums(self):
        valid = """\
Detected image type: ESP32-S3
6 segments
Checksum: 14 (valid)
Validation Hash: abcdef (valid)
"""
        validate_esp_image_info(valid, "esp32s3")
        cases = (
            (valid.replace("ESP32-S3", "ESP32-C2"), "chip mismatch"),
            (valid.replace("(valid)", "(invalid)", 1), "checksum"),
            (
                valid.replace(
                    "Validation Hash: abcdef (valid)", "Validation Hash: abcdef (invalid)"
                ),
                "SHA-256 digest",
            ),
            (valid.replace("6 segments", "0 segments"), "no segments"),
        )
        for output, expected_error in cases:
            with (
                self.subTest(expected_error=expected_error),
                self.assertRaisesRegex(PackageError, expected_error),
            ):
                validate_esp_image_info(output, "esp32s3")


if __name__ == "__main__":
    unittest.main()
