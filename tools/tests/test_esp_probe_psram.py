"""ESP probe: in-package PSRAM from esptool's eFuse feature lines (no devices).

Samples follow the connect output of the pinned esptool versions: 4.14.0 (ESP-IDF 5.5,
"Chip is ..." / "Features: ...") and 5.3.1 (ESP-IDF 6.1, labels padded to 20 columns), with
feature items as each target's get_chip_features() and get_chip_description() build them.
"""

from __future__ import annotations

import contextlib
import io
import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from newmota.catalog import resolve_environment
from newmota.device import PsramProbe
from newmota.platforms.esp import device as esp_device
from newmota.platforms.esp.device import EspIdfFlasher, _psram_from_probe, _psram_summary

MB = 1024 * 1024


def v4(description: str, features: str) -> str:
    return f"Chip is {description}\nFeatures: {features}\nCrystal is 40MHz\n"


def v5(description: str, features: str) -> str:
    return (
        f"{'Chip type:':<20}{description}\n"
        f"{'Features:':<20}{features}\n"
        f"{'Crystal frequency:':<20}40MHz\n"
    )


class EspProbePsramTest(unittest.TestCase):
    def check(self, target, output, embedded, size_bytes, evidence):
        self.assertEqual(
            _psram_from_probe(target, output), PsramProbe(embedded, size_bytes, evidence)
        )

    def test_esp32s3_reports_size_and_vendor(self):
        item = "Embedded PSRAM 8MB (AP_3v3)"
        self.check(
            "esp32s3",
            v4("ESP32-S3 (QFN56) (revision v0.2)", f"WiFi, BLE, {item}"),
            True,
            8 * MB,
            item,
        )
        self.check(
            "esp32s3",
            v5(
                "ESP32-S3 (QFN56) (revision v0.2)",
                f"Wi-Fi, BT 5 (LE), Dual Core + LP Core, 240MHz, Embedded Flash 8MB (XMC), {item}",
            ),
            True,
            8 * MB,
            item,
        )
        self.check(
            "esp32s3",
            v4("ESP32-S3 (QFN56) (revision v0.2)", "WiFi, BLE, Embedded PSRAM 2MB (AP_3v3)"),
            True,
            2 * MB,
            "Embedded PSRAM 2MB (AP_3v3)",
        )

    def test_esp32s3_omits_the_item_without_embedded_psram(self):
        self.check(
            "esp32s3", v4("ESP32-S3 (QFN56) (revision v0.2)", "WiFi, BLE"), False, None, None
        )
        self.check(
            "esp32s3",
            v5("ESP32-S3 (QFN56) (revision v0.2)", "Wi-Fi, BT 5 (LE), Dual Core + LP Core, 240MHz"),
            False,
            None,
            None,
        )

    def test_unknown_psram_capability_stays_unknown(self):
        item = "Unknown Embedded PSRAM (AP_3v3)"
        self.check(
            "esp32s3",
            v4("ESP32-S3 (QFN56) (revision v0.2)", f"WiFi, BLE, {item}"),
            None,
            None,
            item,
        )

    def test_esp32s2_names_presence_and_absence(self):
        tail = "ADC and temperature sensor calibration in BLK2 of efuse V2"
        self.check(
            "esp32s2",
            v4(
                "ESP32-S2FNR2 (revision v0.0)",
                f"WiFi, Embedded Flash 4MB, Embedded PSRAM 2MB, {tail}",
            ),
            True,
            2 * MB,
            "Embedded PSRAM 2MB",
        )
        self.check(
            "esp32s2",
            v5(
                "ESP32-S2 (revision v0.0)",
                f"Wi-Fi, Single Core, 240MHz, No Embedded Flash, No Embedded PSRAM, {tail}",
            ),
            False,
            None,
            "No Embedded PSRAM",
        )

    def test_esp32_package_decides(self):
        # External PSRAM beside a D0WD-V3 (WROVER) has no eFuse trace.
        self.check(
            "esp32",
            v4(
                "ESP32-D0WD-V3 (revision v3.1)",
                "WiFi, BT, Dual Core, 240MHz, VRef calibration in efuse, Coding Scheme None",
            ),
            False,
            None,
            None,
        )
        self.check(
            "esp32",
            v5(
                "ESP32-PICO-V3-02 (revision v3.0)",
                "Wi-Fi, BT, Dual Core + LP Core, 240MHz, Embedded Flash, Embedded PSRAM, "
                "Vref calibration in eFuse, Coding Scheme None",
            ),
            True,
            None,
            "Embedded PSRAM",
        )
        # esptool names the package but adds no PSRAM item; ESP-IDF's chip_info.c does.
        self.check(
            "esp32",
            v4(
                "ESP32-D0WDR2-V3 (revision v3.1)",
                "WiFi, BT, Dual Core, 240MHz, VRef calibration in efuse, Coding Scheme None",
            ),
            True,
            None,
            "ESP32-D0WDR2-V3 (revision v3.1)",
        )
        self.check(
            "esp32",
            v5(
                "ESP32-D0WDR2-V3 (revision v3.1)",
                "Wi-Fi, BT, Dual Core + LP Core, 240MHz, Coding Scheme None",
            ),
            True,
            None,
            "ESP32-D0WDR2-V3 (revision v3.1)",
        )

    def test_esp32c5_and_c61_report_only_in_esptool_4(self):
        self.check(
            "esp32c5",
            v4(
                "ESP32-C5NR8 (revision v1.0)",
                "Wi-Fi 6 (dual-band), BT 5 (LE), IEEE802.15.4, Single Core + LP Core, 240MHz, "
                "No Embedded Flash, Embedded PSRAM 8MB (AP_3v3)",
            ),
            True,
            8 * MB,
            "Embedded PSRAM 8MB (AP_3v3)",
        )
        self.check(
            "esp32c61",
            v4(
                "ESP32-C61NF4 (revision v1.0)",
                "Wi-Fi 6, BT 5 (LE), Single Core, 160MHz, Embedded Flash 4MB, No Embedded PSRAM",
            ),
            False,
            None,
            "No Embedded PSRAM",
        )
        self.check(
            "esp32c5",
            v5(
                "ESP32-C5 (revision v1.0)",
                "Wi-Fi 6 (dual-band), BT 5 (LE), IEEE802.15.4, Single Core + LP Core, 240MHz",
            ),
            None,
            None,
            None,
        )
        self.check(
            "esp32c61",
            v5("ESP32-C61 (revision v1.0)", "Wi-Fi 6, BT 5 (LE), Single Core, 160MHz"),
            None,
            None,
            None,
        )

    def test_targets_without_a_psram_feature_stay_unknown(self):
        self.check(
            "esp32p4", v4("ESP32-P4 (revision v1.0)", "High-Performance MCU"), None, None, None
        )
        self.check(
            "esp32p4",
            v5("ESP32-P4 (revision v3.1)", "Dual Core + LP Core, 400MHz"),
            None,
            None,
            None,
        )
        self.check(
            "esp32c3",
            v4("ESP32-C3 (QFN32) (revision v0.4)", "WiFi, BLE, Embedded Flash 4MB (XMC)"),
            None,
            None,
            None,
        )
        self.check(
            "esp32s31",
            v5(
                "ESP32-S31 (revision v0.0)",
                "Wi-Fi 6, BT 5.4 (LE), IEEE802.15.4, Dual Core + LP Core, 300MHz",
            ),
            None,
            None,
            None,
        )

    def test_secure_download_mode_prints_no_features(self):
        self.check("esp32s3", "Chip is ESP32-S3 in Secure Download Mode\n", None, None, None)
        self.check(
            "esp32s3", f"{'Chip type:':<20}ESP32-S3 in Secure Download Mode\n", None, None, None
        )

    def test_summary_never_reads_absence_as_no_psram(self):
        self.assertEqual(
            _psram_summary(PsramProbe(True, 8 * MB, "Embedded PSRAM 8MB (AP_3v3)")),
            "PSRAM: embedded 8 MB",
        )
        self.assertEqual(
            _psram_summary(PsramProbe(True, None, "ESP32-D0WDR2-V3 (revision v3.1)")),
            "PSRAM: embedded, size not reported (ESP32-D0WDR2-V3 (revision v3.1))",
        )
        self.assertEqual(
            _psram_summary(PsramProbe(False, None, None)),
            "PSRAM: none embedded (external PSRAM cannot be detected by probe)",
        )
        self.assertEqual(
            _psram_summary(PsramProbe(None, None, None)),
            "PSRAM: unknown (esptool does not report it; "
            "external PSRAM cannot be detected by probe)",
        )


class EspProbeRecordTest(unittest.TestCase):
    def test_probe_records_psram(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name).resolve()
        connect = (
            v4("ESP32-S3 (QFN56) (revision v0.2)", "WiFi, BLE, Embedded PSRAM 8MB (AP_3v3)")
            + "MAC: 24:58:7c:00:00:01\n"
        )
        outputs = {
            "flash-id": connect + "Manufacturer: c8\nDevice: 4018\nDetected flash size: 16MB\n",
            "get-security-info": connect + "Flags: 0x00000000 (0b0)\n",
        }

        def esptool(flasher, chip, port, baud, before, after, command, *arguments, **_):
            return subprocess.CompletedProcess([], 0, outputs[command], "")

        printed = io.StringIO()
        with (
            mock.patch.object(esp_device, "WORK_DIR", root / "work"),
            mock.patch.object(esp_device, "ROOT", root),
            mock.patch.object(esp_device, "_security_from_info", lambda _: {}),
            mock.patch.object(EspIdfFlasher, "_esptool", esptool),
            contextlib.redirect_stdout(printed),
        ):
            result = EspIdfFlasher().probe(
                resolve_environment("esp32s3-qio-opi-8m-8m"), "/dev/null", None
            )
        record = json.loads((result.work_dir / "probe.json").read_text(encoding="utf-8"))
        self.assertEqual(record["schema"], 2)
        self.assertEqual(record["description"], "ESP32-S3 (QFN56) (revision v0.2)")
        self.assertEqual(
            record["psram"],
            {"embedded": True, "size_bytes": 8 * MB, "evidence": "Embedded PSRAM 8MB (AP_3v3)"},
        )
        self.assertEqual(result.psram, PsramProbe(True, 8 * MB, "Embedded PSRAM 8MB (AP_3v3)"))
        self.assertEqual(printed.getvalue().splitlines()[-1], "PSRAM: embedded 8 MB")


if __name__ == "__main__":
    unittest.main()
