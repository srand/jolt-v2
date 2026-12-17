import json
import pathlib

import pytest

from units import length

# A data file of the task (pytest.data): the job can read it.
CASES = json.loads((pathlib.Path(__file__).parent / "data" / "lengths.json").read_text())


@pytest.mark.parametrize("value,unit,to,expected", CASES)
def test_converts(value, unit, to, expected):
    assert length(value, unit, to) == pytest.approx(expected)


def test_unknown_unit():
    with pytest.raises(ValueError, match="'yd'"):
        length(1, "yd", "m")
