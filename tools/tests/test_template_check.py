"""Checks which functions a build template may repeat."""

from __future__ import annotations

import unittest
from dataclasses import replace

from newmota.catalog import load_environments
from newmota.hardware import check_template, load_gpio_registry
from newmota.model import ROOT, CatalogError
from newmota.topology import resolve_pin_topology


class TemplateCheckTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        registry = load_gpio_registry()
        cls.values = {
            item.identity.symbol: registry.wire_value(item.identity.base)
            for item in registry.functions
        }
        cls.environment = load_environments()["pico2-w"]
        topology = resolve_pin_topology(
            cls.environment, ROOT / "build" / "unused", write_header=False
        )
        cls.slots = topology.definition.template_slots
        usable = {
            pin.pin for pin in topology.pins if pin.available and "output" in pin.capabilities
        }
        cls.free = [slot for slot, pin in enumerate(cls.slots) if pin in usable]

    def check(self, *symbols: str) -> list[str]:
        gpio = [0] * len(self.slots)
        for slot, symbol in zip(self.free, symbols):
            gpio[slot] = self.values[symbol]
        environment = replace(self.environment, template={"GPIO": gpio})
        return check_template(environment, {"USE_ENERGY": True})

    def test_fixed_levels_and_flags_may_repeat(self):
        for pair in (
            ("GPIO_OUTPUT_HI", "GPIO_OUTPUT_HI"),
            ("GPIO_OUTPUT_LO", "GPIO_OUTPUT_LO"),
            ("GPIO_OUTPUT_HI", "GPIO_OUTPUT_LO"),
            ("GPIO_OPTION_A", "GPIO_OPTION_A"),
        ):
            with self.subTest(pair=pair):
                self.assertEqual(self.check(*pair), [])

    def test_other_functions_may_not_repeat(self):
        with self.assertRaisesRegex(CatalogError, "repeats the function"):
            self.check("GPIO_REL1", "GPIO_REL1_INV")


if __name__ == "__main__":
    unittest.main()
