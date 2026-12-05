#!/usr/bin/env python3
"""Equivalence-test driver for the Python implementations of the ported steps.

The Python scripts are library modules for most phase-1 steps, so the harness needs a small
deterministic caller. This file is test-only (never shipped). It prints the same JSON shape the
Rust CLI's `--json`/`--result-json` mode prints, and raises the original exceptions (so the last
traceback line is the failure class the harness compares).

Usage: driver.py <repo> <module> <command> [args...]
"""
import contextlib
import datetime
import io
import json
import sys
from pathlib import Path

repo = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(repo / "scripts"))
module, command, *args = sys.argv[2:]


def emit(value):
    print(json.dumps(value, indent=2))


def flag(args, name, default=None):
    if name in args:
        index = args.index(name)
        return args[index + 1]
    return default


def positional(args):
    """Arguments that are not a `--flag value` pair."""
    out, index = [], 0
    while index < len(args):
        if args[index].startswith("--"):
            index += 2
        else:
            out.append(args[index])
            index += 1
    return out


if module == "game_profiles":
    import game_profiles

    game = Path(positional(args)[0])
    if command == "profile":
        emit(game_profiles.profile(game))
    elif command == "title-id":
        emit(game_profiles.title_id(game))
    elif command == "module-path":
        name = positional(args)[1]
        path = game_profiles.module_path(game, name)
        emit(str(path) if path else None)
    else:
        raise SystemExit(f"unknown game_profiles command {command}")

elif module == "gamepad":
    import gamepad

    if command == "resolve":
        choice = positional(args)[0]
        output = flag(args, "--probe-output", "")
        style, faces, name = gamepad.resolve(choice, output)
        emit([style, faces, name])
    elif command == "parse":
        output = flag(args, "--probe-output", "")
        pad = gamepad.parse_gamepad(output)
        emit(None if pad is None else {"style": pad[0], "faces": pad[1], "name": pad[2]})
    else:
        raise SystemExit(f"unknown gamepad command {command}")

elif module == "guest_memory":
    import guest_memory

    if command == "pool-mb":
        print(guest_memory.pool_mb(flag(args, "--dmem-mb")))
    elif command == "physical-memory-mb":
        emit(guest_memory.physical_memory_mb())
    elif command == "warning":
        physical = flag(args, "--physical-mb")
        emit(guest_memory.memory_warning(flag(args, "--dmem-mb"),
                                         None if physical is None else int(physical),
                                         flag(args, "--stream-memory", "cached")))
    else:
        raise SystemExit(f"unknown guest_memory command {command}")

elif module == "save_backup":
    import save_backup

    user = Path(positional(args)[0])
    now_text = flag(args, "--now")
    now = (datetime.datetime.strptime(now_text, "%Y%m%d-%H%M%S")
           if now_text else None)
    keep = int(flag(args, "--keep", save_backup.KEEP))
    if command == "backup":
        made = save_backup.backup(user, now, keep)
        emit(str(made) if made else None)
    elif command == "list":
        emit(save_backup.list_backups(user))
    elif command == "restore":
        name = positional(args)[1]
        safety = save_backup.restore(user, name, now)
        emit(str(safety) if safety else None)
    else:
        raise SystemExit(f"unknown save_backup command {command}")

elif module == "graphics_options":
    import graphics_options

    if command == "read-ini":
        emit(dict(graphics_options.read_ini(Path(positional(args)[0]))))
    elif command == "prepare":
        paths = positional(args)
        extra = []
        index = 0
        while index < len(args):
            if args[index] == "--extra":
                extra.append(args[index + 1])
                index += 2
            else:
                index += 1
        options, reverted = graphics_options.prepare(Path(paths[0]), Path(paths[1]), extra)
        emit({"options": options, "reverted": reverted})
    elif command == "patch-names":
        names = json.loads(flag(args, "--names-json"))
        options = json.loads(flag(args, "--options-json"))
        emit(graphics_options.patch_names(names, options))
    elif command == "restrict":
        names = json.loads(flag(args, "--names-json"))
        available = json.loads(flag(args, "--available-json"))
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            kept = graphics_options.restrict_to_available(names, available)
        sys.stdout.write(buffer.getvalue())
        result = flag(args, "--result-json")
        if result:
            Path(result).write_text(json.dumps(kept, indent=2), encoding="utf-8")
        else:
            emit(kept)
    elif command == "applied-engine-fps":
        print(graphics_options.applied_engine_fps(json.loads(flag(args, "--names-json"))))
    elif command == "environment":
        emit(graphics_options.environment(json.loads(flag(args, "--options-json"))))
    else:
        raise SystemExit(f"unknown graphics_options command {command}")

elif module == "mods":
    import mods

    game = flag(args, "--game")
    game = Path(game) if game else None
    where = Path(positional(args)[0]) if positional(args) else Path(".")
    if command == "discover":
        emit(mods.discover(where, game))
    elif command == "selected":
        config = flag(args, "--config")
        emit(mods.selected(where, Path(config) if config else None, game))
    elif command == "patch-files":
        emit([str(path) for path in mods.patch_files(where)])
    elif command == "enabled-patch-files":
        config = flag(args, "--config")
        enabled = flag(args, "--enabled", "1") != "0"
        emit([str(path) for path in mods.enabled_patch_files(
            where, Path(config) if config else None, enabled, game)])
    elif command == "mod-info":
        info = mods.mod_info(where, game)
        info["image"] = str(info["image"]) if info["image"] else None
        emit(info)
    elif command == "conflicts":
        names = json.loads(flag(args, "--names-json"))
        emit([[path, mods] for path, mods in mods.conflicts(where, names, game)])
    elif command == "apply-preset":
        order, disabled = mods.apply_preset(json.loads(flag(args, "--preset-json")),
                                            json.loads(flag(args, "--available-json")))
        emit([order, disabled])
    else:
        raise SystemExit(f"unknown mods command {command}")

elif module == "game_update":
    import game_update

    paths = [Path(value) for value in positional(args)]
    if command == "check-pair":
        base, update = game_update.check_pair(paths[0], paths[1])
        emit([str(base), str(update)])
    elif command == "layered":
        update = game_update.layered(paths[0], paths[1], paths[2])
        emit(str(update))
    elif command == "create-view":
        view = game_update.create_view(paths[0], paths[1], paths[2])
        emit(str(view))
    elif command == "game-file":
        emit(str(game_update.game_file([str(path) for path in paths[1:]], paths[0])))
    elif command == "remove-view":
        game_update.remove_view(paths[0])
    elif command == "remove-leftovers":
        game_update.remove_leftovers(paths[0])
    else:
        raise SystemExit(f"unknown game_update command {command}")

else:
    raise SystemExit(f"unknown module {module}")
