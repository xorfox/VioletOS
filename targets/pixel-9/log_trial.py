"""Boot a Pixel 9 probe image with the USB log channel and print its log.

    python3 targets/pixel-9/log_trial.py IMAGE [--host build/tokay/tokay-host]
                                              [--timeout 400] [--json OUT.json]

An image built with `--radio-usb-log` holds for its value, then brings the
read-only gadget up and serves the loader's log over vendor request 0x52 for a
fixed window. This boots it, waits for the phone to leave the bus, reads the log
as soon as the gadget answers - again while it grows, so the lines the log phase
itself adds are included - waits for Fastboot to come back, and prints the log
with the value the report held for.

The length of the trial is no longer the channel for these images: the log says
which value was held for, and every register the report read is in it. Nothing
here writes a partition; the only command sent is `fastboot boot`.
"""
import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import radio_trial  # noqa: E402  the trial runner's fastboot and presence helpers


def read_log(host, timeout=25):
    """The log the gadget serves, or None while it is not answering."""
    try:
        result = subprocess.run([host, "log"], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    if result.returncode != 0 or not result.stdout:
        return None
    return result.stdout


def value_held(log):
    """The value the report held for, from the log's own line."""
    found = re.search(r"holding (\d+) s for value (\d+)", log or "")
    return int(found.group(2)) if found else None


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", help="the boot.img to boot as a RAM trial")
    parser.add_argument("--host", default="build/tokay/tokay-host", help="the host reader (default %(default)s)")
    parser.add_argument("--timeout", type=float, default=400.0)
    parser.add_argument("--list-cmd", default=radio_trial.DEFAULT_LIST_CMD)
    parser.add_argument("--json", help="append this trial to a JSON lines file")
    args = parser.parse_args()

    radio_trial.ensure_fastboot(args.list_cmd)
    started = time.time()
    result = subprocess.run([radio_trial.FASTBOOT, "boot", args.image],
                            capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f"log_trial: fastboot boot failed: {result.stdout}{result.stderr}".strip())

    while radio_trial.present(args.list_cmd):
        if time.time() - started > 90:
            raise SystemExit("log_trial: the phone never left the bus; the image did not start")
        time.sleep(0.05)
    left = time.time()
    deadline = left + args.timeout

    # The gadget is up from before the report, so the log is read as it grows -
    # and a report that faults still leaves what came before it readable. Reading
    # stops when the phone is back in Fastboot, which is the end of the trial.
    log = None
    read_at = None
    left_bus = False
    while time.time() < deadline:
        if not left_bus and not radio_trial.present(args.list_cmd):
            left_bus = True
        again = read_log(args.host)
        if again is not None and (log is None or len(again) > len(log)):
            log = again
            if read_at is None:
                read_at = time.time()
        # Fastboot is the end of the trial only once the phone has left the bus:
        # it is still in Fastboot for a moment after `fastboot boot`.
        # Fastboot or Android both mean the trial is over: a loader that faulted
        # resets and the phone boots Android.
        if left_bus and radio_trial.mode() is not None:
            break
        time.sleep(3.0)
    if log is None:
        raise SystemExit(f"log_trial: the gadget never answered within {args.timeout} s; "
                         "the image's log phase did not enumerate")
    back = time.time()

    print(log, end="" if log.endswith("\n") else "\n")
    value = value_held(log)
    print(f"--- log read {read_at - left:.1f} s after the phone left the bus; "
          f"off the bus {back - left:.2f} s; the report held for value {value}")
    if args.json:
        with open(args.json, "a") as f:
            f.write(json.dumps({"image": args.image, "log_read_after": round(read_at - left, 2),
                                "off_seconds": round(back - left, 3), "value": value,
                                "log_bytes": len(log), "at": time.strftime("%Y-%m-%d %H:%M:%S")}) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
