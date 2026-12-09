"""Reject malformed transport options before opening a listener or device."""

from pathlib import Path
import subprocess


root = Path(__file__).resolve().parents[1]
command = [
    str(root / "iec61850_csv_server"), str(root / "tests/fixtures/demo.icd"),
    "15099", "--ied", "DemoIED", "--ap", "AP1", "--no-goose-model", "--validate",
]

valid = subprocess.run(
    command + ["--iec104-port", "0", "--iec101-parity", "E", "--modbus-baud", "9600"],
    check=True, capture_output=True, text=True, timeout=5,
)
assert "Validation OK" in valid.stderr + valid.stdout

for option, value in [
    ("--iec104-port", "off"),
    ("--iec104-port", "2404junk"),
    ("--iec101-link-address", "9999999999999999999"),
    ("--iec101-parity", "Even"),
    ("--modbus-baud", "9600junk"),
    ("--modbus-data-bits", "7junk"),
    ("--modbus-stop-bits", "3"),
    ("--fieldbus", "spa"),
    ("--map-spa", "legacy.csv"),
    ("--spa-baud", "9600"),
]:
    result = subprocess.run(
        command + [option, value], capture_output=True, text=True, timeout=5,
    )
    assert result.returncode != 0, (option, value, result.stderr + result.stdout)
    assert "Validation OK" not in result.stderr + result.stdout

print("Malformed IEC and Modbus options and removed options rejected")
