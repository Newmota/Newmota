"""Host-side checks for profile defaults that depend on the chip."""

from __future__ import annotations

import unittest
from dataclasses import replace

from newmota.catalog import load_environments
from newmota.features import OPTIONAL_FEATURES, feature_values
from newmota.host import BuildError
from newmota.platforms.esp.build import ULP_COPROCESSORS

BLE_FEATURES = ("USE_BLE", "USE_BLE_SENSORS", "USE_MATTER_BLE")


class FeatureDefaultsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.environments = load_environments()

    def values(self, name: str) -> dict[str, bool]:
        return feature_values(self.environments[name])

    def test_ulp_default_targets_match_the_esp_adapter(self):
        self.assertEqual(set(OPTIONAL_FEATURES["USE_BERRY_ULP"].targets), set(ULP_COPROCESSORS))

    def test_standard_builds_ble_where_the_chip_has_it(self):
        for name in ("esp32", "esp32c3", "esp32c6", "bl602-4m", "bl616dk", "bw16-4m", "pico2-w"):
            values = self.values(name)
            for feature in BLE_FEATURES:
                self.assertTrue(values[feature], f"{feature} in {name}")

    def test_no_ble_default_without_a_supported_radio_or_in_compact(self):
        for name in ("esp32s2", "esp32p4", "bl618dgdk", "generic-bk7252-4m", "bl602-2m", "pico-w"):
            values = self.values(name)
            for feature in BLE_FEATURES:
                self.assertFalse(values[feature], f"{feature} in {name}")

    def test_ulp_default_only_on_targets_with_a_coprocessor(self):
        self.assertTrue(self.values("esp32")["USE_BERRY_ULP"])
        self.assertFalse(self.values("esp32c3")["USE_BERRY_ULP"])
        self.assertFalse(self.values("esp32c61")["USE_BERRY_ULP"])

    def test_neural_speech_is_off_and_only_for_esp_and_bk7258(self):
        for name, allowed in (
            ("esp32", True),
            ("generic-t5-e1-8m", True),
            ("generic-bk7252-4m", False),
            ("bl616dk", False),
            ("bw16-4m", False),
            ("pico2-w", False),
        ):
            self.assertFalse(self.values(name)["USE_AUDIO_SANOTTS"], name)
            environment = self.environments[name]
            speaking = replace(
                environment, features={**environment.features, "USE_AUDIO_SANOTTS": True}
            )
            if allowed:
                self.assertTrue(feature_values(speaking)["USE_AUDIO_SANOTTS"], name)
            else:
                with self.assertRaises(BuildError, msg=name):
                    feature_values(speaking)


if __name__ == "__main__":
    unittest.main()
