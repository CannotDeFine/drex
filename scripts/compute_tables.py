"""Dispatch the two CSV commands with this installation's SDK and CLI."""

from pathlib import Path
import sys

from compute_demo import install_stop_handler
from compute_sdk import load_sdk


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("predict", "nearest"):
        sys.exit("expected drex predict or drex nearest")
    action = sys.argv.pop(1)
    try:
        load_sdk()
    except RuntimeError as error:
        sys.exit(f"drex {action}: {error}")

    from compute_table import run
    if action == "predict":
        from batch_predict import main as command
    else:
        from nearest_rows import main as command

    run(command, f"drex {action}", Path(__file__).resolve().parents[1] / "drex-client")


if __name__ == "__main__":
    install_stop_handler()
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
