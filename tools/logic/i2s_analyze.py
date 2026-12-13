#!/usr/bin/env python3
"""Analyse a DSLogic raw capture of the FeatherTalk Smart I/O I2S output.

The capture is produced by ``dsview-cli capture --raw-output``.  The raw file
holds the byte plane stream of the DSLogic hardware: the data is a sequence of
frames and every frame contains one eight byte block per enabled channel.
Each block carries 64 consecutive samples of that channel, least significant
bit first.  This script de-interleaves that stream into per channel bit
planes and reports what the I2S bus is doing.

Example::

    python i2s_analyze.py capture.raw --samplerate 50000000 \
        --channels 4 --bclk 0 --ws 1 --sdo 2 --mclk 3 --samples 400000
"""

import argparse
import sys

try:
    import numpy as np
except ImportError:  # pragma: no cover - numpy is required for the fast path
    np = None


def deinterleave(raw, channels, first_sample, count):
    """Return one numpy array of 0/1 samples per channel.

    ``first_sample``/``count`` select a window of the capture; the full
    capture is several hundred megabytes at 50 MS/s so only the window that
    is actually inspected is expanded.
    """
    if np is None:
        raise SystemExit("numpy is required: pip install numpy")

    frame_bytes = channels * 8
    frames = len(raw) // frame_bytes
    total_samples = frames * 64
    if first_sample + count > total_samples:
        count = max(0, total_samples - first_sample)

    out = []
    for c in range(channels):
        # Bit index of the first sample of the window inside the channel.
        start = first_sample
        # Sample index of the window, expressed in 64 sample blocks.
        block0 = start // 64
        block1 = (start + count + 63) // 64
        blocks = block0, block1

        # Gather the 8 byte blocks of this channel for the requested blocks.
        buf = bytearray((blocks[1] - blocks[0]) * 8)
        for b in range(blocks[0], blocks[1]):
            base = b * frame_bytes + c * 8
            chunk = raw[base:base + 8]
            if len(chunk) < 8:
                break
            buf[(b - blocks[0]) * 8:(b - blocks[0]) * 8 + 8] = chunk

        bits = np.unpackbits(np.frombuffer(bytes(buf), dtype=np.uint8),
                             bitorder="little")
        offset = start - blocks[0] * 64
        out.append(bits[offset:offset + count])
    return out


def edges(samples):
    """Return the sample indices of the rising edges."""
    idx = np.nonzero((samples[1:] == 1) & (samples[:-1] == 0))[0] + 1
    return idx


def pulse_stats(samples, label):
    """Report the period, duty cycle and frequency of a clock like signal."""
    up = edges(samples)
    down = np.nonzero((samples[1:] == 0) & (samples[:-1] == 1))[0] + 1
    print(f"  {label}: transitions up={len(up)} down={len(down)} "
          f"(samples={len(samples)})")
    if len(up) < 3:
        print(f"  {label}: no stable edges, signal is static")
        return None
    period = np.diff(up).astype(np.float64)
    print(f"  {label}: period median={np.median(period):.2f} samples "
          f"min={period.min():.0f} max={period.max():.0f}")
    if len(down) >= 2:
        # Pair every rising edge with the first falling edge that follows it.
        # The window can start in the middle of a pulse, so the falling edges
        # before the first rising edge have to be skipped.
        first = int(np.searchsorted(down, up[0]))
        n = min(len(up) - 1, len(down) - first)
        if n > 0:
            high = (down[first:first + n] - up[:n]).astype(np.float64)
            high = high[high > 0]
            if len(high):
                duty = float(np.median(high)) / float(np.median(period))
                print(f"  {label}: high time median={np.median(high):.2f} samples "
                      f"duty={duty * 100:.1f}%")
    return up


def decode_i2s(bclk, ws, sdo, samplerate, slots=32, slot_bits=32):
    """Decode an I2S stream.

    The data line is sampled on the rising edge of the bit clock.  Standard
    I2S delays the data by one bit clock after the word select changes.
    Returns a list of (left, right) 32 bit words.
    """
    up = edges(bclk)
    if len(up) < 64:
        print("  I2S: not enough bit clock edges")
        return []
    # Keep the rising edges that are inside the analysed window.
    up = up[up >= 16]
    # The value of the word select is sampled together with the bit clock.
    ws_at = ws[up]
    # Data is valid one bit clock after the edge (I2S one bit delay).
    data = sdo[np.minimum(up + 1, len(sdo) - 1)]

    words = []
    current = 0
    bit = 0
    slot_index = 0
    prev_ws = ws_at[0]
    for i in range(len(up)):
        level = ws_at[i]
        if level != prev_ws:
            # Word select changed: the previous slot has been completed.
            words.append((slot_index, current))
            current = 0
            bit = 0
            slot_index = 0
            prev_ws = level
        current = (current << 1) | int(data[i])
        bit += 1
        if bit == slot_bits:
            words.append((slot_index, current))
            current = 0
            bit = 0
            slot_index += 1
    return words


def frames_of(raw, channels, count):
    """Return the first ``count`` raw frames of the byte plane stream.

    One frame holds one eight byte block per enabled channel; the blocks are
    the per channel sample streams, least significant bit first.  Printing the
    frames makes the layout of the capture visible without decoding it.
    """
    frame_bytes = channels * 8
    out = []
    for index in range(count):
        start = index * frame_bytes
        if start + frame_bytes > len(raw):
            break
        out.append(raw[start:start + frame_bytes])
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("raw", help="raw file written by dsview-cli --raw-output")
    parser.add_argument("--samplerate", type=float, required=True)
    parser.add_argument("--channels", type=int, default=4)
    parser.add_argument("--bclk", type=int, default=0)
    parser.add_argument("--ws", type=int, default=1)
    parser.add_argument("--sdo", type=int, default=2)
    parser.add_argument("--mclk", type=int, default=-1)
    parser.add_argument("--first", type=int, default=0,
                        help="first sample of the analysis window")
    parser.add_argument("--samples", type=int, default=200000,
                        help="number of samples of the analysis window")
    parser.add_argument("--slot-bits", type=int, default=32)
    parser.add_argument("--frames", type=int, default=0,
                        help="print this many raw frames and exit")
    args = parser.parse_args(argv)

    with open(args.raw, "rb") as handle:
        raw = handle.read()

    frame_bytes = args.channels * 8
    total = (len(raw) // frame_bytes) * 64
    print(f"raw file      : {args.raw} ({len(raw)} bytes)")
    print(f"channels      : {args.channels}")
    print(f"total samples : {total} ({total / args.samplerate * 1000:.2f} ms "
          f"at {args.samplerate / 1e6:.3f} MS/s)")

    if args.frames:
        print()
        print(f"first {args.frames} raw frame(s), {frame_bytes} bytes each "
              "(8 byte block per channel):")
        for index, frame in enumerate(frames_of(raw, args.channels, args.frames)):
            blocks = [frame[c * 8:(c + 1) * 8].hex() for c in range(args.channels)]
            print(f"  frame {index}: " + " | ".join(blocks))
        values = sorted(set(raw))
        print(f"  distinct byte values in the capture: "
              f"{[hex(v) for v in values]}")
        return 0

    planes = deinterleave(raw, args.channels, args.first, args.samples)
    names = ["CH%d" % i for i in range(args.channels)]
    print("analysis window: first=%d samples=%d" % (args.first, len(planes[0])))
    print()

    for i, plane in enumerate(planes):
        changes = int(np.count_nonzero(plane[1:] != plane[:-1]))
        print(f"  {names[i]}: ones={int(np.count_nonzero(plane))}/{len(plane)} "
              f"changes={changes}")

    print()
    print("clocks")
    pulse_stats(planes[args.bclk], "BCLK")
    if args.mclk >= 0:
        pulse_stats(planes[args.mclk], "MCLK")
    if args.ws >= 0:
        up = edges(planes[args.ws])
        if len(up) > 2:
            period = np.diff(up).astype(np.float64)
            print(f"  WS : {len(up)} rising edges, period median="
                  f"{np.median(period):.2f} samples "
                  f"({args.samplerate / np.median(period):.1f} Hz)")

    print()
    print("i2s")
    words = decode_i2s(planes[args.bclk], planes[args.ws], planes[args.sdo],
                       args.samplerate, slot_bits=args.slot_bits)
    if words:
        for i, (slot, value) in enumerate(words[:16]):
            print(f"  slot {slot}: 0x{value:08X} ({value})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
