#!/usr/bin/env python3
"""Summarize the GPU DRM test section of a FreeBSD UART log."""

import argparse
from pathlib import Path
import re

from clean_console import clean_console


START = "=== GPU DRM (agxdrm.ko, drm/asahi UAPI) ==="
DONE = "=== GPU DRM done ==="
COUNTERS = {
    "renders": "Renders submitted",
    "renders_retired": "Renders retired",
    "render_peak_in_flight": "Peak renders in flight",
}
COUNTER = re.compile(r"dev\.apple_agx\.0\.(\w+): ([0-9]+)")
TEST_FAILURE = re.compile(
    r"^(?:\[[ABST]\] )?(?:"
    r"(?:agxtest|vkstore|vkdraw|vkdepth)\b.*\bFAIL(?:ED)?\b"
    r"|vk\w+: VkResult -?[0-9]+"
    r"|>>> parallel still running after )",
    re.IGNORECASE,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    try:
        console = clean_console(args.log.read_bytes())
    except OSError as exc:
        parser.error(str(exc))

    # The earlier GPU initialization section prints the same counters at zero.
    _, _, section = console.rpartition(START + "\n")
    results, done, _ = section.partition(DONE + "\n")
    counters = {}
    failures = []
    for line in results.splitlines():
        match = COUNTER.fullmatch(line)
        if match and match[1] in COUNTERS:
            counters[match[1]] = int(match[2])
        if TEST_FAILURE.match(line):
            failures.append(line)

    for name, label in COUNTERS.items():
        print(f"{label}: {counters.get(name, 'missing')}")
    for line in failures:
        print(f"Failed test: {line}")
    submitted = counters.get("renders")
    retired = counters.get("renders_retired")
    mismatch = submitted is not None and retired is not None and submitted != retired
    if mismatch:
        print("Submitted and retired render totals differ.")

    if failures or mismatch:
        print("GPU DRM: FAIL")
        return 1
    if not done or counters.keys() != COUNTERS.keys():
        print("GPU DRM: INCOMPLETE (missing completion marker or final counters)")
        return 2
    print("GPU DRM: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
