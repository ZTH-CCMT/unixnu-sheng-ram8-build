#!/usr/bin/env python3
"""Configure first setup on a fresh build only. Never mount or modify live Data."""
import argparse
import json
from pathlib import Path
import tomllib

PROFILE = "macos-27.3-26C5035r"
SEED_TOOL = "scripts/make-macos-data-seed.py"
SECTION = '["os_overrides"."' + PROFILE + '"."payload"."runtime"]'


def runtime(board):
    r = board["os_overrides"][PROFILE]["payload"]["runtime"]
    if (r["target"], r["build"], r["data_seed_tool"]) != ("macos27", "26C5035r", SEED_TOOL):
        raise ValueError("unexpected profile or seed tool")
    return r


def configure(source):
    before = tomllib.loads(source)
    target = runtime(before)
    if target.get("skip_setup") is not True:
        raise ValueError("unexpected initial setup policy")
    active = False
    lines = source.splitlines(keepends=True)
    edits = 0
    for i, line in enumerate(lines):
        if line.strip().startswith("["):
            active = line.strip() == SECTION
        if active and line.strip() == '"skip_setup" = true':
            lines[i] = line.replace("true", "false")
            edits += 1
    out = "".join(lines)
    target["skip_setup"] = False
    if edits != 1 or tomllib.loads(out) != before:
        raise ValueError("expected only a macOS setup change")
    return out


def check_workdir(work):
    cache = work / "runtime" / "data.dbr"
    if cache.exists() or cache.is_symlink():
        raise ValueError("Data already present. Fresh-runner build only; existing data left intact.")


def check_result(board_file, work):
    config = runtime(tomllib.loads(board_file.read_text(encoding="utf-8")))
    request = json.loads((work/"runtime/request.json").read_text(encoding="utf-8"))
    if config["skip_setup"] is not False or request.get("skip_setup") is not False:
        raise ValueError("Setup Assistant skipped in effective build profile")
    if request.get("init_data") is not True or request.get("data_seed_tool") != SEED_TOOL:
        raise ValueError("expected the first-install seed builder")
    if any(request.get(k) != config[k] for k in ("target", "build", "data_gib")):
        raise ValueError("macOS runtime mismatch")
    if Path(request["data_ramdisk"]).resolve() != (work/"runtime/data.dbr").resolve():
        raise ValueError("unexpected seed input")
    if not (work/"runtime/data.dbr").stat().st_size:
        raise ValueError("missing generated seed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("phase", choices=("prepare", "verify"))
    parser.add_argument("board", type=Path)
    parser.add_argument("work", type=Path)
    a = parser.parse_args()
    if a.phase == "prepare":
        check_workdir(a.work)
        a.board.write_text(configure(a.board.read_text(encoding="utf-8")), encoding="utf-8")
    else:
        check_result(a.board, a.work)
    print("Fresh macOS setup profile", a.phase, "OK")
