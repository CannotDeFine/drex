"""Stateless presentation shared by experiments, never measurement or orchestration."""

import unicodedata


def cell(value):
    text = str(value)
    return "".join(char if unicodedata.category(char) not in ("Cc", "Cf", "Cs")
                   else f"\\u{ord(char):04x}" for char in text)


def width(text):
    return sum(0 if unicodedata.combining(char) else 2 if unicodedata.east_asian_width(char) in ("W", "F")
               else 1 for char in text)


def table(headers, rows, right=()):
    rows = [list(map(cell, row)) for row in rows]
    headers = list(map(cell, headers))
    if not headers or any(len(row) != len(headers) for row in rows):
        raise ValueError("table rows must match the nonempty header")
    sizes = [max(width(row[index]) for row in [headers, *rows]) for index in range(len(headers))]
    border = "+" + "+".join("-" * (size + 2) for size in sizes) + "+"

    def render(row):
        values = []
        for index, value in enumerate(row):
            padding = " " * (sizes[index] - width(value))
            values.append(" " + (padding + value if index in right else value + padding) + " ")
        return "|" + "|".join(values) + "|"

    return "\n".join([border, render(headers), border, *(render(row) for row in rows), border])


def header(device, scope, control, config, run):
    print(f"DReX // EXPERIMENT / {cell(device.upper())}", flush=True)
    print(f"Scope: {cell(scope)}", flush=True)
    print(f"Control: {cell(control)}", flush=True)
    print(f"Measurement: {config['duration_seconds']}s | windows: {config['window_seconds']}s | "
          f"shares: {config['low_share']}:{config['high_share']} | tolerance: {100 * config['relative_tolerance']:g}%", flush=True)
    print(f"Results: {cell(run)}", flush=True)
    if "workload_mode" in config:
        print(f"Workload: {cell(config['workload_mode'])} | in-flight iterations: {config['in_flight_iterations']}", flush=True)
    if "switch_seconds" in config:
        print(f"Switch: at {config['switch_seconds']}s | low {config['low_share']} -> {config['high_share']} | "
              f"high {config['high_share']} -> {config['low_share']} | settling: {config['settle_seconds']}s", flush=True)


def workloads(config, devices, state="running", result=None):
    rows = []
    for name in ("low", "high"):
        device = devices[name] if isinstance(devices, dict) else devices
        rate = result.get(name, {}).get("throughput_iterations_per_second") if result else None
        rows.append([name, state, device, f"{config[name + '_share']}/100",
                     "-" if rate is None else f"{rate:.2f}"])
    print("\nWorkloads", flush=True)
    print(table(["WORKLOAD", "STATE", "DEVICE", "SHARE", "THROUGHPUT (iter/s)"], rows, right=(4,)), flush=True)


def window(index, total, low, high):
    ratio = "-" if low <= 0 else f"{high / low:.4f}"
    print(f"window {index:02d}/{total:02d} | low={low:.2f} iter/s | high={high:.2f} iter/s | high/low={ratio}", flush=True)


def outcome(result, config, devices, run):
    status = result.get("status", "error")
    if "observed_ratio" in result:
        workloads(config, devices, state="succeeded", result=result)
    phases = result.get("phases", [])
    if phases:
        last = phases[-1]
        workloads(dict(config, low_share=last["shares"][0], high_share=last["shares"][1]),
                  devices, state="succeeded", result=last)
        print("\nPhases", flush=True)
        phase_rows = [[phase["name"], f"{phase['shares'][0]}/100", f"{phase['shares'][1]}/100",
                       f"{phase['low']['throughput_iterations_per_second']:.2f}",
                       f"{phase['high']['throughput_iterations_per_second']:.2f}",
                       f"{phase['observed_ratio']:.4f}", f"{phase['expected_ratio']:.4f}",
                       f"{phase['relative_error_percent']:.2f}%", "PASS" if phase["passed"] else "FAIL"] for phase in phases]
        print(table(["PHASE", "LOW SHARE", "HIGH SHARE", "LOW (iter/s)", "HIGH (iter/s)",
                     "HIGH/LOW", "TARGET", "ERROR", "OUTCOME"], phase_rows, right=(3, 4, 5, 6, 7)), flush=True)
    completed = status in ("passed", "failed")
    rows = [["Execution", "COMPLETED" if completed else status.upper()],
            ["Acceptance", ("PASS" if status == "passed" else "FAIL") if completed else "NOT EVALUATED"]]
    if "observed_ratio" in result:
        rows += [["Expected high/low", f"{result['expected_ratio']:.4f}"],
                 ["Measured high/low", f"{result['observed_ratio']:.4f}"],
                 ["Relative error", f"{result['relative_error_percent']:.2f}%"],
                 ["Tolerance", f"{100 * config['relative_tolerance']:.2f}%"]]
        for name in ("low", "high"):
            percent = result[name].get("observed_cpu_utilization_percent")
            if percent is not None:
                rows.append([f"CPU time ({name})", f"{percent:.2f}%"])
    if result.get("error"):
        rows.append(["Diagnostic", result["error"]])
    checks = result.get("checks", {})
    if checks:
        workloads(config, devices, state="succeeded", result=result)
        for name in ("low", "high"):
            percent = result[name]["observed_cpu_utilization_percent"]
            error = result[name]["relative_error_percent"]
            rows.append([f"CPU time ({name})", f"{percent:.2f}%; error {error:.2f}%"])
        rows += [[name.replace("_", " ").capitalize(), "PASS" if passed else "FAIL"]
                 for name, passed in checks.items()]
    if phases:
        rows += [["Phase checks", f"{sum(bool(phase['passed']) for phase in phases)}/{len(phases)} passed"],
                 ["Throughput direction", "PASS" if result["direction_passed"] else "FAIL"],
                 ["low after/before", f"{result['change_factors']['low']:.4f}"],
                 ["high after/before", f"{result['change_factors']['high']:.4f}"],
                 ["Tolerance per phase", f"{100 * config['relative_tolerance']:.2f}%"]]
    print("\nResult", flush=True)
    print(table(["METRIC", "VALUE"], rows), flush=True)
    print(f"Record: {cell(run / 'result.json')}", flush=True)
