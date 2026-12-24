"""Render the dashboard with simulated Home Assistant states using Jinja2 and PyYAML."""

from pathlib import Path
from types import SimpleNamespace

from jinja2 import StrictUndefined
from jinja2.sandbox import ImmutableSandboxedEnvironment
import yaml


def render(pulse_name="water pulses", devices=("meter",), **overrides):
    readings = {
        "Cold water": 10.81, "Hot water": 8.66,
        f"Cold {pulse_name}": 271, f"Hot {pulse_name}": 189,
        "Cold session": 10, "Hot session": 10, "Total session": 20,
        "Litres per cycle": 10, "Calibrate cold water": 99,
        "Calibrate hot water": 98, "Summation delivered": "unavailable",
    }
    readings.update(overrides)
    states = [
        SimpleNamespace(
            domain="number" if name.startswith(("Calibrate", "Litres")) else "sensor",
            name=f"Bathroom {name}", state=str(value),
        )
        for name, value in readings.items()
    ]
    env = ImmutableSandboxedEnvironment(undefined=StrictUndefined)
    env.tests["is_device_attr"] = lambda entity, attr, model: (
        entity in devices and attr == "model" and model == "XIAO-WaterDual"
    )
    env.filters["device_id"] = lambda entity: entity
    env.globals.update(
        integration_entities=lambda domain: [*devices, *devices, "other"] if domain == "zha" else [],
        device_entities=lambda device: states if device == "meter" else [],
        expand=lambda values: values,
        is_number=lambda value: value not in ("unknown", "unavailable"),
    )
    card = Path(__file__).resolve().parents[1] / "zha" / "water-meter-card.yaml"
    config = yaml.safe_load(card.read_text())
    assert config["type"] == "markdown"
    return env.from_string(config["content"]).render()


def test_card():
    for name in ("pulses", "water pulses"):
        view = render(name)
        assert view.count("### ") == 3
        assert "Initial | 8.100 m³" in view
        assert "271 pulses | 2.710 m³" in view
        assert "**10.810 m³**" in view
        assert "Initial | 6.770 m³" in view
        assert "189 pulses | 1.890 m³" in view
        assert "**8.660 m³**" in view
        assert "Last Session" in view
        assert "Cold | 10 L\nHot | 10 L\nTotal | 20 L" in view
        assert "Calculated using 10 L per pulse." in view
    assert "Set `meter`" in render(devices=())
    assert "Set `meter`" in render(devices=("meter", "second"))
    missing = render(**{"Cold water": "unavailable", "Hot session": "unknown", "Cold session": 0})
    assert "**Current** | **—**" in missing and "Initial | —" in missing
    assert "Hot | —" in missing and "Cold | 0 L" in missing
    assert "271 pulses | —" in render(**{"Litres per cycle": "unavailable"})
    assert "271 pulses | 1.355 m³" in render(**{"Litres per cycle": 5})


if __name__ == "__main__":
    test_card()
    print("PASS grouped water dashboard")
