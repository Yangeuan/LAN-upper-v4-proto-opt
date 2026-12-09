"""Compare a Wave 2 TDMS export against the device recording, including NI timestamps."""
import argparse
from collections import defaultdict
from io import BytesIO
from pathlib import Path
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from read_wd_v2 import load_record_meta, read_segment_v2


def unpack(stream, fmt):
    parser = struct.Struct("<" + fmt)
    return parser.unpack(stream.read(parser.size))


def string(stream):
    size, = unpack(stream, "I")
    return stream.read(size).decode("utf-8")


def read_tdms(path):
    samples = defaultdict(bytearray)
    props = defaultdict(dict)
    counts = {}
    with path.open("rb") as stream:
        while stream.read(4) == b"TDSm":
            flags, version, size, raw_offset = unpack(stream, "IIQQ")
            assert version == 4713 and flags & 8 and not flags & 32
            meta = BytesIO(stream.read(raw_offset))
            channels = []
            for _ in range(unpack(meta, "I")[0]):
                name = string(meta)
                index, = unpack(meta, "I")
                if index != 0xffffffff:
                    channels.append(name)
                    if index:
                        kind, dimension, count = unpack(meta, "IIQ")
                        assert index == 20 and kind == 2 and dimension == 1
                        counts[name] = count
                for _ in range(unpack(meta, "I")[0]):
                    key = string(meta)
                    kind, = unpack(meta, "I")
                    if kind == 0x20:
                        value = string(meta)
                    elif kind == 0x44:
                        fraction, seconds = unpack(meta, "Qq")
                        value = ((seconds - 2082844800) * 10**9
                                 + ((fraction * 10**9 + 2**63) >> 64))
                    else:
                        value, = unpack(meta, {3: "i", 4: "q", 7: "I", 8: "Q", 10: "d", 33: "?"}[kind])
                    props[name][key] = value
            assert meta.tell() == raw_offset
            assert sum(2 * counts[ch] for ch in channels) == size - raw_offset
            for ch in channels:
                samples[ch].extend(stream.read(2 * counts[ch]))
        assert stream.tell() == path.stat().st_size
    return samples, props


def verify(record, tdms):
    meta, anchors = load_record_meta(record)
    expected = defaultdict(bytearray)
    for segment in sorted(record.glob("seg-*.bin")):
        _, channels = read_segment_v2(segment)
        for ch, values in channels.items():
            expected[ch].extend(values.tobytes())
    samples, props = read_tdms(tdms)
    assert len(samples) == len(expected) == 4
    utc = anchors[0]["epoch_ns"] - meta["time"]["tai_minus_utc_s"] * 10**9
    for channel in meta["channels"]:
        name = "/'WD6522'/'{}'".format(channel["name"])
        assert props[name]["wf_start_time"] == utc
        assert props[name]["NI_Scale[0]_Linear_Slope"] == channel["scale_v_per_lsb"]
        assert len(samples[name]) == 23552 * 2 and samples[name] == expected[channel["ch"]]
    print("4 x 23552 Int16 samples match, all slopes match, timestamp error 0 ns")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", type=Path)
    parser.add_argument("tdms", type=Path)
    args = parser.parse_args()
    verify(args.record, args.tdms)
