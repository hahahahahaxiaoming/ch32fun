"""Extract the two ID fields from an isolated BP26 AICE scan capture."""

import argparse
import configparser
from pathlib import Path
import re
from zipfile import ZipFile


D4_EDGE = re.compile(rb"(?<=\x00)\x01|(?<=\x01)\x00")
D6_RISING = re.compile(rb"(?<=\x00)\x01")


def decode_scan_capture(path):
    with ZipFile(path) as archive:
        metadata = configparser.ConfigParser()
        metadata.read_string(archive.read("metadata").decode("utf-8"))
        device = metadata["device 1"]
        if (device["unitsize"], device["probe5"], device["probe7"]) != ("1", "D4", "D6"):
            raise ValueError("Expected FX2 byte samples with D4 data and D6 clock")
        rate = {"16 MHz": 16_000_000, "24 MHz": 24_000_000}.get(device["samplerate"])
        if rate is None:
            raise ValueError("Use a verified 16 MHz or 24 MHz capture")
        stream = device["capturefile"]
        files = [name for name in archive.namelist() if re.fullmatch(re.escape(stream) + r"(?:-\d+)?", name)]
        files.sort(key=lambda name: 0 if name == stream else int(name.rsplit("-", 1)[1]))
        samples = b"".join(archive.read(name) for name in files)

    data = samples.translate(bytes((value >> 4) & 1 for value in range(256)))
    clock = samples.translate(bytes((value >> 6) & 1 for value in range(256)))
    groups = []
    for edge in D4_EDGE.finditer(data):
        position = edge.start()
        if not groups or position - groups[-1][-1] > rate // 1_000:
            groups.append([])
        groups[-1].append(position)

    for group in groups:
        if len(group) != 386:
            continue
        start, end = group[0], group[-1]
        rising = [start - 1 + edge.start() for edge in D6_RISING.finditer(clock[start - 1:end + 1])]
        if len(rising) != 732:
            continue
        fields = tuple(
            sum(data[rising[first + 3 * bit]] << bit for bit in range(32))
            for first in (514, 637)
        )
        if fields[0] != fields[1]:
            raise ValueError(f"ID fields disagree at {start * 1000 / rate:.3f} ms: {fields!r}")
        yield start * 1000 / rate, fields[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", nargs="+", type=Path)
    args = parser.parse_args()
    for path in args.capture:
        scans = list(decode_scan_capture(path))
        if not scans:
            parser.error(f"No verified scan window in {path}")
        for time_ms, idcode in scans:
            print(f"{path.parent.name} {time_ms:10.3f} ms ID=0x{idcode:08X}")


if __name__ == "__main__":
    main()

