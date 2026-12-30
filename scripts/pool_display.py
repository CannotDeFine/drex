"""Terminal view for the private pool. All ratios come from Agent counters."""

import os
import shutil
import sys
import time


MIN_COLUMNS = 72
MIN_LINES = 21
BLUE = "38;5;111"
CYAN = "38;5;117"
MINT = "38;5;115"
MUTED = "38;5;245"
GOLD = "38;5;180"


def paint(text, style):
    return f"\033[{style}m{text}\033[0m"


def fits(size):
    return size.columns >= MIN_COLUMNS and size.lines >= MIN_LINES


def enabled(plain):
    return (not plain and sys.stdout.isatty() and "NO_COLOR" not in os.environ
            and os.environ.get("TERM") != "dumb" and fits(shutil.get_terminal_size()))


def product_side(device):
    # Older demo Agents always used 96.
    side = int(device["labels"].get("drex.demo.gemm_side", 96))
    if not 1 <= side <= 512:
        raise ValueError("invalid GPU benchmark size")
    return side


def comparison(fg, bg, target, uneven):
    service = fg.service_ns / bg.service_ns
    throughput = fg.rate / bg.rate
    error = "unequal work" if uneven else f"{throughput / target - 1:+.2%}"
    return (f"Target {target}:1    Time {service:.4f}:1 ({service / target - 1:+.3%})"
            f"    Rate {throughput:.3f}:1 ({error})")


def render(devices, tasks, metrics, phase, remaining, event_at, uneven, columns, pending):
    """Render a consistent snapshot after placement and weight confirmation."""
    width = min(columns - 4, 96)
    bar_size = width - 52
    rule = paint("─" * width, MUTED)
    primary, target, revision = tasks["gpu-fg"]
    title = ("Reservation", "Sharing", "Rebalance")[phase - 1]
    stage = f"{phase}/3  {title}  {remaining:4.1f}s"
    stats = f"{len(devices)} nodes   {len(devices)} devices   {len(metrics)} tasks   {pending} pending"
    status = "● RUNNING"
    heading = "   Heterogeneous Resource Pool"
    header = (paint("DReX", "1;" + CYAN) + heading.ljust(width - 4 - len(status))
              + paint(status, MINT))

    def device(key, number, model):
        info = devices[key]
        is_gpu = info["labels"]["drex.control.timer"] == "cuda-event"
        tag = "CUDA EVENT" if is_gpu else "SIMULATED"
        space = width - 10 - len(tag)
        name = "".join(c if " " <= c <= "~" else " " for c in model[:space]).ljust(width - 8 - len(tag))
        return (paint(number.ljust(8), "1;" + CYAN) + paint(name, "1")
                + paint(tag, MINT if is_gpu else GOLD))

    def row(key, caption, other=None):
        sample = metrics[key]
        total = sample.service_ns + (metrics[other].service_ns if other else 0)
        share = sample.service_ns / total
        filled = round(share * bar_size)
        color = BLUE if key.endswith("-bg") else CYAN
        bar = paint("█" * filled, color) + paint("░" * (bar_size - filled), MUTED)
        return (f"{caption:<12}{bar}" + paint(f"{share:7.1%}", color)
                + f"{tasks[key][1]:>9}{sample.rate:>12,.0f}{sample.service_ns / 1e6:>12,.2f}")

    if phase == 1:
        gpu_lines = [row("gpu-fg", "Foreground"),
                     paint("Background  Waiting to join", MUTED),
                     f"{target}/100 reserved   ·   One active queue, no competing work"]
        event, state = "GPU 01   Foreground started", "RUNNING"
    else:
        gpu_lines = [row("gpu-fg", "Foreground", "gpu-bg"),
                     row("gpu-bg", "Background", "gpu-fg"),
                     comparison(metrics["gpu-fg"], metrics["gpu-bg"], target, uneven)]
        event = ("GPU 01   Background joined  ·  2:1" if phase == 2
                 else "GPU 01   Weights changed  2:1 → 3:1")
        state = f"APPLIED r{revision}"

    main = devices[primary]["model"] if primary == "cuda" else "V100"
    side = product_side(devices[primary])
    workload = f"GPU 01  {side}×{side} FP32   ·   " + ("FG ×2 / BG ×1" if uneven else "Equal batches")
    labels = f"{'Task':<12}{'Service share':<{bar_size + 7}}{'Weight':>9}{'Batches/s':>12}{'Time ms':>12}"
    lines = [
        header, rule, stats.ljust(width - len(stage)) + paint(stage, CYAN), "",
        device(primary, "GPU 01", main), paint(labels, MUTED), *gpu_lines, "",
        device("a100", "GPU 02", "A100"), row("gpu-full", "Worker"), "",
        device("dpu", "DPU 01", "256 KiB copy"),
        row("dpu-fg", "Foreground", "dpu-bg"), row("dpu-bg", "Background", "dpu-fg"),
        rule, paint(event_at, MUTED) + "   " + event.ljust(width - 11 - len(state)) + paint(state, MINT),
        "", paint(workload.ljust(width - 15) + "Ctrl+C to stop".rjust(15), MUTED),
    ]
    return ["  " + line if line else "" for line in lines]


class Dashboard:
    """Use the terminal's alternate screen, never the user's scrollback."""

    def __init__(self, devices, uneven):
        self.devices = devices
        self.uneven = uneven
        self.stage = 0
        self.event_at = ""

    def __enter__(self):
        sys.stdout.write("\033[?1049h\033[?25l\033[2J\033[H  DReX   Starting tasks…")
        sys.stdout.flush()
        return self

    def __exit__(self, *_):
        sys.stdout.write("\033[0m\033[?25h\033[?1049l")
        sys.stdout.flush()

    def update(self, pool, metrics, phase, remaining):
        if phase != self.stage:
            self.stage = phase
            self.event_at = time.strftime("%H:%M:%S")
        size = shutil.get_terminal_size()
        if fits(size):
            rows = render(self.devices, pool.tasks, metrics, phase, remaining,
                          self.event_at, self.uneven, size.columns, pool.pending)
        else:
            rows = [f"DReX   Expand to {MIN_COLUMNS}×{MIN_LINES}"[:max(0, size.columns - 1)]]
        # One write per frame, clearing line tails but not flashing the screen.
        sys.stdout.write("\033[H" + "\033[K\r\n".join(rows) + "\033[J")
        sys.stdout.flush()
