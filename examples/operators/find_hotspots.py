#!/usr/bin/env python3
"""Find overheated equipment in synthetic thermal frames on any pool device.

Start a pool with `drex pool --operators` and export its address first. The
program names an operation, not a device. DReX picks one that offers it.
"""

import argparse
import random
import struct
import subprocess
import sys
import tempfile

WIDTH, HEIGHT = 640, 512


def frame(rng):
    """Centikelvin samples: a 20 C scene with one 75 C joint."""
    pixels = [rng.randrange(29200, 29400) for _ in range(WIDTH * HEIGHT)]
    left, top = rng.randrange(WIDTH - 32), rng.randrange(HEIGHT - 32)
    for y in range(top, top + 32):
        for x in range(left, left + 32):
            pixels[y * WIDTH + x] = rng.randrange(34700, 34900)
    return pixels, (left, top)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", default="auto", help="auto, cpu, gpu, sim-fpga, ...")
    parser.add_argument("--frames", type=int, default=3)
    parser.add_argument("--drex", default="drex", help="path of the drex command")
    args = parser.parse_args()
    rng = random.Random(7)
    frames = [frame(rng) for _ in range(args.frames)]
    with tempfile.NamedTemporaryFile() as config:
        # Blocks of 16 x 16 pixels averaging at least 60 C, hottest first.
        config.write(struct.pack("<IIII", WIDTH, HEIGHT, 33315, 1))
        config.flush()
        result = subprocess.run(
            [args.drex, "call", args.device, "thermal.hotspot", f"--config={config.name}",
             f"--frame={WIDTH * HEIGHT * 2}", "--timings"],
            input=b"".join(struct.pack(f"<{WIDTH * HEIGHT}H", *pixels) for pixels, _ in frames),
            stdout=subprocess.PIPE)
    if result.returncode:
        sys.exit(result.returncode)
    offset = 0
    for index, (_, (left, top)) in enumerate(frames):
        count, = struct.unpack_from("<I", result.stdout, offset)
        offset += 4
        for _ in range(count):
            column, row, mean = struct.unpack_from("<III", result.stdout, offset)
            offset += 12
            print(f"frame {index}: {mean / 100 - 273.15:.1f} C at x={column * 16} y={row * 16} "
                  f"(placed at x={left} y={top})")


if __name__ == "__main__":
    main()
