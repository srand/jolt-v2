import pytest

from units import celsius_to_fahrenheit, fahrenheit_to_celsius


def test_freezing():
    assert celsius_to_fahrenheit(0) == 32


def test_boiling():
    assert celsius_to_fahrenheit(100) == 212


@pytest.mark.slow
def test_round_trip():
    for c in range(-100, 1001):
        assert fahrenheit_to_celsius(celsius_to_fahrenheit(c)) == pytest.approx(c)
