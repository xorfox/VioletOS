"""Boot a Pixel 9 probe image and measure how long the phone stays off the bus.

    python3 targets/pixel-9/radio_trial.py IMAGE [--base 20] [--step 1]
                                            [--overhead SECONDS] [--timeout 400]
                                            [--list-cmd "CMD"] [--json OUT.json]
                                            [--selftest]

A `--radio-report` image holds BASE + value seconds and then resets, so the
value is what this measures. The phone's bootloader rewrites the ramoops
console zone on every boot and this handset has no serial adapter, so a probe's
log cannot be read back; the length of the trial is the channel.

Presence is read with `--list-cmd`, which must print one line per USB device and
return non-zero when the phone is absent. The default greps `ioreg` for the
handset's name, which is enough for one-second resolution; a libusb lister is
faster and is what `--list-cmd` is for.

Nothing here writes a partition: the only command sent is `fastboot boot`.
"""
import argparse
import json
import os
import subprocess
import sys
import time

FASTBOOT = "/Users/nass/Library/Android/sdk/platform-tools/fastboot"
ADB = "/Users/nass/Library/Android/sdk/platform-tools/adb"
DEFAULT_LIST_CMD = "ioreg -p IOUSB -w0 | grep -q 'Pixel 9'"


def present(list_cmd):
    """True while the phone is on the bus. The command's exit status is the answer."""
    return subprocess.run(list_cmd, shell=True, capture_output=True).returncode == 0


def mode():
    """'fastboot', 'adb' or None, for the report after a trial."""
    fb = subprocess.run([FASTBOOT, "devices"], capture_output=True, text=True).stdout.strip()
    if fb:
        return "fastboot"
    ad = subprocess.run([ADB, "devices"], capture_output=True, text=True).stdout.splitlines()
    if len(ad) > 1 and ad[1].strip():
        return "adb"
    return None


def bootloader_answers():
    """`fastboot devices` only proves the phone enumerates. A bootloader wedged
    inside a handler (an abandoned `fastboot fetch`, for one) enumerates and
    still answers nothing, so ask it a question."""
    try:
        result = subprocess.run([FASTBOOT, "getvar", "product"], capture_output=True, text=True, timeout=25)
    except subprocess.TimeoutExpired:
        return False
    return "tokay" in (result.stdout + result.stderr)


def ensure_fastboot(list_cmd, wait=180):
    if mode() != "fastboot" and mode() == "adb":
        subprocess.run([ADB, "reboot", "bootloader"], capture_output=True)
    deadline = time.time() + wait
    while time.time() < deadline:
        if mode() == "fastboot":
            if not bootloader_answers():
                raise SystemExit("radio_trial: the bootloader enumerates but does not answer commands; "
                                 "it is wedged, and a power hold of about 30 seconds recovers it")
            return True
        time.sleep(2)
    raise SystemExit("radio_trial: the phone is not in Fastboot and would not go there")


def trial(image, list_cmd, timeout, poll=0.05):
    """Boot `image`; return (left, back, back_mode) as seconds on the clock."""
    if not present(list_cmd):
        raise SystemExit("radio_trial: the phone is not on the bus")
    started = time.time()
    result = subprocess.run([FASTBOOT, "boot", image], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f"radio_trial: fastboot boot failed: {result.stdout}{result.stderr}".strip())
    left = back = None
    deadline = started + timeout
    while time.time() < deadline:
        now = time.time()
        here = present(list_cmd)
        if left is None and not here:
            left = now
        elif left is not None and here:
            back = now
            break
        time.sleep(poll)
    if left is None:
        raise SystemExit("radio_trial: the phone never left the bus; the image did not start")
    if back is None:
        raise SystemExit(f"radio_trial: the phone did not come back within {timeout} s")
    return left, back, mode()


def decode(off_seconds, base, step, overhead):
    """The value the hold carried, given the measured time off the bus."""
    return int(round((off_seconds - overhead - base) / step))


def build_report(label, address, shift, bits, base, out_root, fastboot_reset=True, watchdog_reset=True,
                 const=None, service_watchdog=False, scale=1, chunk=0, bringup=None, options=None):
    """Build a report image: one register field, a constant, or a bring-up.

    `fastboot_reset` writes reboot mode 0xfc; `watchdog_reset` then resets with
    the watchdog, which is the combination that brings the phone back to
    Fastboot (a PSCI reset comes back as Android)."""
    out = os.path.join(out_root, f"tokay-report-{label}")
    command = [sys.executable, "targets/pixel-9/build.py", "--radio-probe",
               "--report-base", str(base), "--report-scale", str(scale),
               "--report-chunk", str(chunk), "--out", out]
    options = options or {}
    if bringup == "bt":
        command.append("--bt-bringup")
        if options.get("sweep"):
            command.append("--bt-sweep")
        if "sweep_pair" in options:
            command += ["--bt-sweep-pair", str(options["sweep_pair"])]
        if "baud_rate" in options:
            command += ["--bt-baud-rate", str(options["baud_rate"])]
        if options.get("rts"):
            command.append("--bt-rts")
        if "field" in options:
            command += ["--bt-field", options["field"], "--bt-nibble", str(options.get("nibble", 0))]
    elif bringup == "wifi":
        command += ["--wifi-bringup", "--wifi-stage", str(options.get("stage", 1))]
        if "field" in options:
            command += ["--wifi-field", options["field"]]
    elif const is not None:
        command += ["--report-const", str(const)]
    else:
        command += ["--radio-report",
                    f"{int(address, 16) if isinstance(address, str) else address:#x}:{shift}:{bits}"]
    if fastboot_reset:
        command.append("--fastboot-reset")
    if watchdog_reset:
        command.append("--radio-watchdog")
    if not service_watchdog:
        # Reloading the watchdogs during the hold ended the trial at once on
        # the handset: 1, 6 and 16 second holds all came back after 88 seconds.
        command.append("--radio-no-watchdog-service")
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"radio_trial: building {label} failed: {result.stdout}{result.stderr}".strip())
    return os.path.join(out, "boot.img")


def batch(plan_path, args):
    """Build and run one trial per plan entry, appending each result to --json.

    Only a trial that comes back as Fastboot is a usable sample: the same hold
    measured through an Android boot reads about 70 seconds longer. A sample
    that came back as Android is retried.
    """
    with open(plan_path) as f:
        plan = json.load(f)
    for entry in plan:
        image = build_report(entry["label"], entry.get("address", "0"), entry.get("shift", 0),
                             entry.get("bits", 8), args.base, args.out_root,
                             not args.watchdog, not args.psci_reset, entry.get("const"),
                             args.service_watchdog, int(args.step), entry.get("chunk", 0),
                             entry.get("bringup"), entry)
        value = None
        for attempt in range(1, args.attempts + 1):
            left, back, back_mode = trial(image, args.list_cmd, args.timeout)
            off = back - left
            value = decode(off, args.base, args.step, args.overhead)
            if back_mode == "fastboot" or args.accept_android:
                break
            print(f"{entry['label']:>18}   attempt {attempt} came back as {back_mode}; retrying")
        print(f"{entry['label']:>18} = {value}  (off the bus {off:.2f} s, back as {back_mode})")
        if args.json:
            with open(args.json, "a") as f:
                f.write(json.dumps({**entry, "image": image, "off_seconds": round(off, 3),
                                    "value": value, "returned_as": back_mode,
                                    "attempts": attempt,
                                    "at": time.strftime("%Y-%m-%d %H:%M:%S")}) + "\n")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", nargs="?", help="the boot.img to boot as a RAM trial")
    parser.add_argument("--base", type=int, default=20, help="the image's --report-base (default 20)")
    parser.add_argument("--step", type=float, default=1.0, help="seconds per unit of the reported value")
    parser.add_argument("--overhead", type=float, default=0.0,
                        help="seconds the reset and the bootloader add around the hold; calibrate with --report-const")
    parser.add_argument("--timeout", type=float, default=400.0)
    parser.add_argument("--list-cmd", default=DEFAULT_LIST_CMD)
    parser.add_argument("--json", help="append this trial to a JSON lines file")
    parser.add_argument("--batch", metavar="PLAN.json",
                        help="build and run one --radio-report trial per entry of a plan "
                             "([{label, address, shift, bits}, ...])")
    parser.add_argument("--out-root", default="build/sel4", help="where --batch builds its images")
    parser.add_argument("--watchdog", action="store_true",
                        help="with --batch, end each image with the plain watchdog reset instead of reboot mode 0xfc")
    parser.add_argument("--psci-reset", action="store_true",
                        help="with --batch, write reboot mode 0xfc and reset with PSCI instead of the watchdog")
    parser.add_argument("--service-watchdog", action="store_true",
                        help="with --batch, reload the watchdogs during the hold; off by default because it "
                             "ended the trial at once on the handset")
    parser.add_argument("--attempts", type=int, default=3,
                        help="with --batch, how many times to retry a sample that came back as Android")
    parser.add_argument("--accept-android", action="store_true",
                        help="with --batch, keep a sample that came back as Android instead of retrying")
    parser.add_argument("--selftest", action="store_true",
                        help="measure a simulated phone that is absent for 27 s and check the decoding")
    args = parser.parse_args()

    if args.selftest:
        # A fake presence command: absent until the clock passes the start time
        # plus 27 seconds, then present. It checks the measurement and the
        # decoding without a phone.
        fake = "test $(( $(date +%s) - $FAKE_START )) -ge 27"
        started = int(time.time())
        env = {"FAKE_START": str(started)}
        left = back = None
        while back is None:
            now = time.time()
            here = subprocess.run(fake, shell=True, env=env, capture_output=True).returncode == 0
            if left is None and not here:
                left = now
            elif left is not None and here:
                back = now
            time.sleep(0.05)
            if now - started > 60:
                raise SystemExit("radio_trial: selftest timed out")
        off = back - left
        value = decode(off, base=20, step=1.0, overhead=0.0)
        print(f"selftest: off the bus {off:.2f} s, decoded value {value} (expected 7)")
        return 0 if abs(value - 7) <= 1 else 1

    if not args.image and not args.batch:
        parser.error("an image or --batch is required unless --selftest is given")
    ensure_fastboot(args.list_cmd)
    try:
        if args.batch:
            return batch(args.batch, args)
        left, back, back_mode = trial(args.image, args.list_cmd, args.timeout)
    except subprocess.TimeoutExpired:
        raise SystemExit("radio_trial: fastboot did not answer; the bootloader is wedged and a power hold recovers it")
    off = back - left
    value = decode(off, args.base, args.step, args.overhead)
    record = {
        "image": args.image, "off_seconds": round(off, 3), "base": args.base, "step": args.step,
        "overhead": args.overhead, "value": value, "returned_as": back_mode,
        "at": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    print(f"off the bus {off:.2f} s; with base {args.base}, step {args.step} and overhead "
          f"{args.overhead} the reported value is {value}; the phone came back as {back_mode}")
    if args.json:
        with open(args.json, "a") as f:
            f.write(json.dumps(record) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
