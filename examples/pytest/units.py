"""Unit conversions, the module the tests in tests/ test."""

_METRES = {"mm": 0.001, "cm": 0.01, "m": 1.0, "km": 1000.0, "in": 0.0254, "ft": 0.3048}


def length(value, unit, to):
    """Converts a length from one unit to another."""
    try:
        return value * _METRES[unit] / _METRES[to]
    except KeyError as e:
        raise ValueError(f"unknown unit {e.args[0]!r}") from None


def celsius_to_fahrenheit(c):
    return c * 9 / 5 + 32


def fahrenheit_to_celsius(f):
    return (f - 32) * 5 / 9
