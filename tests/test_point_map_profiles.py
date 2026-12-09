"""Validate independent IEC 101/104 addresses and per-profile duplicate checks."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
header = ('iec_status_path,source,iec101_ca,iec101_ioa,iec104_ca,iec104_ioa,'
          'status_type_id,iec101,iec104,enabled\n')
path1 = 'DemoIED/Demo/GGIO1.Ind1.stVal'
path2 = 'DemoIED/Demo/GGIO1.Ind2.stVal'


with tempfile.TemporaryDirectory() as tmp:
    point_map = Path(tmp) / 'points.csv'

    def check(rows, expected, options=()):
        point_map.write_text(header + rows)
        result = subprocess.run([
            str(root / 'iec61850_csv_server'), str(root / 'tests/fixtures/demo.icd'), '15099',
            '--ied', 'DemoIED', '--ap', 'P1', '--mms-bind', '127.0.0.1', '--no-goose-model',
            '--point-map', str(point_map), '--iec101-serial', '/dev/null',
            '--iec104-port', '2404', '--validate', *options
        ], cwd=root, capture_output=True, text=True)
        assert (result.returncode == 0) == expected, result.stdout + result.stderr
        return result.stdout + result.stderr

    first = f'{path1},iec61850,3,1001,2,1234,1,1,1,1\n'
    assert 'Validation OK' in check(first, True)
    second = f'{path2},iec61850,4,1002,2,1234,1,1,1,1\n'
    assert 'duplicate CA/IOA' in check(first + second, False)
    assert 'exceeds enabled protocol address length' in check(
        f'{path1},iec61850,3,65537,2,1234,1,1,1,1\n', False,
        ('--iec101-ioa-len', '2'))

    retired = f'{path2},spa,4,1002,2,1235,1,1,1,1\n'
    assert "unsupported source 'spa'" in check(first + retired, False)
    active_modbus = ('--modbus-tcp', '127.0.0.1')
    assert "invalid source or fieldbus columns" in check(first + retired, False, active_modbus)


print('Independent IEC 101/104 CSV addresses and validation OK')
