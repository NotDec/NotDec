#!/usr/bin/env python3

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path


def normalize_text(text: str) -> str:
    text = text.replace("\r\n", "\n").strip()
    if not text:
        return ""
    return "\n".join(line.rstrip() for line in text.split("\n")).strip()


def format_command(cmd: list[str]) -> str:
    return " ".join(subprocess.list2cmdline([part]) for part in cmd)


def resolve_path(base: Path, path_str: str | None) -> Path | None:
    if path_str is None:
        return None
    path = Path(path_str)
    if path.is_absolute():
        return path
    return (base / path).resolve()


def load_manifest(path: Path) -> dict:
    return json.loads(path.read_text())


def expand_template(value: str, manifest_dir: Path, project_root: Path, workdir: Path) -> str:
    return value.format(
        manifest_dir=str(manifest_dir),
        project_root=str(project_root),
        workdir=str(workdir),
    )


def expand_args(
    raw_args: list[str],
    manifest_dir: Path,
    project_root: Path,
    workdir: Path,
) -> list[str]:
    return [
        expand_template(arg, manifest_dir=manifest_dir, project_root=project_root, workdir=workdir)
        for arg in raw_args
    ]


def build_case_env(base_env: dict[str, str], manifest: dict, case: dict) -> dict[str, str]:
    env = dict(base_env)
    env.update(manifest.get("env", {}))
    env.update(case.get("env", {}))
    return env


def notdec_command_succeeded(
    process: subprocess.CompletedProcess[str],
    ir_output_path: Path,
    snapshot_path: Path,
) -> bool:
    if process.returncode != 0:
        return False
    if "IR parsing failed:" in process.stdout:
        return False
    for path in (ir_output_path, snapshot_path):
        if not path.exists() or path.stat().st_size == 0:
            return False
    return True


def format_log_section(
    title: str,
    command: list[str],
    process: subprocess.CompletedProcess[str],
) -> str:
    return (
        f"## {title}\n"
        f"$ {format_command(command)}\n"
        f"exit={process.returncode}\n\n"
        f"{process.stdout}"
    )


def write_log(log_path: Path, sections: list[str]) -> None:
    log_path.write_text("\n\n".join(sections) + "\n")


def run_command(
    *,
    title: str,
    command: list[str],
    cwd: Path,
    env: dict[str, str],
) -> tuple[subprocess.CompletedProcess[str], str]:
    process = subprocess.run(
        command,
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    return process, format_log_section(title, command, process)


def resolve_prep_program(
    prep: dict,
    manifest_dir: Path,
    project_root: Path,
    env: dict[str, str],
) -> str:
    """Pick the compiler/opt used by source_prep.

    Candidates come from ``binaries`` (new) or ``binary`` (legacy), in order.
    ``NOTDEC_TEST_CLANG`` overrides them so one machine can point the suite at a
    locally built clang; the absolute path is what the manifest previously
    hard-coded, which made the suite fail on any machine without clang-14.
    """
    candidates = prep.get("binaries")
    if candidates is None:
        candidates = prep.get("binary")
    if isinstance(candidates, str):
        candidates = [candidates]
    override = env.get("NOTDEC_TEST_CLANG")
    if override:
        candidates = [override, *(candidates or [])]
    for candidate in candidates or []:
        expanded = expand_template(candidate, manifest_dir, project_root, manifest_dir)
        if os.sep in expanded or "/" in expanded:
            path = Path(expanded)
            if path.is_file() and os.access(path, os.X_OK):
                return str(path)
            continue
        found = shutil.which(expanded)
        if found:
            return found
    raise RuntimeError(
        "no usable source_prep program; tried "
        + ", ".join(candidates or [])
        + " (set NOTDEC_TEST_CLANG to override)"
    )


def resolve_oracle(manifest: dict, case: dict) -> dict:
    oracle = dict(manifest.get("oracle", {}))
    oracle.update(case.get("oracle", {}))
    oracle.setdefault("kind", "htype-snapshot")
    return oracle


def prepare_case_input(
    *,
    case: dict,
    manifest: dict,
    manifest_dir: Path,
    project_root: Path,
    workdir: Path,
    env: dict[str, str],
) -> tuple[Path, list[str], bool]:
    input_path = resolve_path(manifest_dir, case["input"])
    prep = case.get("source_prep", manifest.get("source_prep"))
    if prep is None:
        return input_path, [], True

    kind = prep.get("kind")
    prepared_input = workdir / f"{case['name']}.input.ll"

    if kind == "clang-ir":
        command = [
            resolve_prep_program(prep, manifest_dir, project_root, env),
            *expand_args(
                prep.get("args", []),
                manifest_dir=manifest_dir,
                project_root=project_root,
                workdir=workdir,
            ),
            str(input_path),
            "-o",
            str(prepared_input),
        ]
    elif kind == "strip-debug":
        # Keep the historical opt default when the manifest does not name one.
        if prep.get("binaries") is None and prep.get("binary") is None:
            prep = {**prep, "binaries": ["opt-14", "opt"]}
        command = [
            resolve_prep_program(prep, manifest_dir, project_root, env),
            *expand_args(
                prep.get("args", ["-strip-debug", "-S"]),
                manifest_dir=manifest_dir,
                project_root=project_root,
                workdir=workdir,
            ),
            str(input_path),
            "-o",
            str(prepared_input),
        ]
    else:
        raise ValueError(f"unsupported source_prep kind: {kind}")

    process, section = run_command(title="prepare", command=command, cwd=project_root, env=env)
    return prepared_input, [section], process.returncode == 0


def prepare_truth(
    *,
    case: dict,
    oracle: dict,
    manifest_dir: Path,
    project_root: Path,
    workdir: Path,
    env: dict[str, str],
) -> tuple[Path | None, list[str], bool]:
    if oracle.get("kind") != "wasm-dwarf-compare":
        return None, [], True

    dwarf_source = resolve_path(
        manifest_dir,
        oracle.get("dwarf_source", case.get("dwarf_source")),
    )
    if dwarf_source is None:
        raise ValueError("wasm-dwarf-compare requires oracle.dwarf_source or case.dwarf_source")

    truth_text_path = workdir / f"{case['name']}.truth.txt"
    truth_path = workdir / f"{case['name']}.truth.json"
    extractor = project_root / "test/tools/extract_wasm_dwarf_truth.py"
    command = [
        sys.executable,
        str(extractor),
        "--input",
        str(dwarf_source),
        "--output",
        str(truth_text_path),
        "--json-output",
        str(truth_path),
    ]
    process, section = run_command(title="prepare_truth", command=command, cwd=project_root, env=env)
    return truth_path, [section], (
        process.returncode == 0 and truth_path.exists() and truth_text_path.exists()
    )


def compare_snapshot(snapshot_path: Path, expected_path: Path | None) -> tuple[bool, dict]:
    if expected_path is None:
        return True, {}
    actual = normalize_text(snapshot_path.read_text())
    expected = normalize_text(expected_path.read_text())
    return actual == expected, {"expected": expected_path, "actual": snapshot_path}


def compare_oracle(
    *,
    case: dict,
    oracle: dict,
    project_root: Path,
    workdir: Path,
    env: dict[str, str],
    snapshot_path: Path,
    expected_path: Path | None,
    truth_path: Path | None,
) -> tuple[bool, list[str], dict]:
    kind = oracle.get("kind", "htype-snapshot")

    if kind == "htype-snapshot":
        matches, details = compare_snapshot(snapshot_path, expected_path)
        return matches, [], details

    if kind != "wasm-dwarf-compare":
        raise ValueError(f"unsupported oracle kind: {kind}")

    if truth_path is None:
        raise ValueError("wasm-dwarf-compare requires truth_path")

    compare_cfg_path = workdir / f"{case['name']}.compare.config.json"
    compare_json_path = workdir / f"{case['name']}.compare.json"
    compare_txt_path = workdir / f"{case['name']}.compare.txt"
    compare_md_path = workdir / f"{case['name']}.compare.md"
    compare_cfg_path.write_text(
        json.dumps(
            {
                "roots": case.get("roots", []),
                "oracle": oracle,
            },
            indent=2,
            sort_keys=True,
        )
        + "\n"
    )

    comparator = project_root / "test/tools/compare_htypes_with_wasm_dwarf.py"
    command = [
        sys.executable,
        str(comparator),
        "--htypes",
        str(snapshot_path),
        "--truth",
        str(truth_path),
        "--config",
        str(compare_cfg_path),
        "--report-json",
        str(compare_json_path),
        "--report-text",
        str(compare_txt_path),
        "--report-markdown",
        str(compare_md_path),
    ]
    process, section = run_command(title="compare_oracle", command=command, cwd=project_root, env=env)
    passed = (
        process.returncode == 0
        and compare_json_path.exists()
        and compare_txt_path.exists()
        and compare_md_path.exists()
    )
    return passed, [section], {
        "report_json": compare_json_path,
        "report_text": compare_txt_path,
        "report_markdown": compare_md_path,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--project-root", required=True)
    parser.add_argument("--workdir", required=True)
    args = parser.parse_args()

    manifest_path = Path(args.manifest).resolve()
    manifest_dir = manifest_path.parent
    project_root = Path(args.project_root).resolve()
    workdir = Path(args.workdir).resolve()
    workdir.mkdir(parents=True, exist_ok=True)

    manifest = load_manifest(manifest_path)
    base_env = os.environ.copy()

    counters = {
        "pass": 0,
        "xfail": 0,
        "skip": 0,
        "fail": 0,
        "xpass": 0,
    }

    suite_name = manifest.get("suite", manifest_path.stem)
    default_args = manifest.get("default_args", [])

    print(f"Running suite: {suite_name}")

    for case in manifest["cases"]:
        name = case["name"]
        env = build_case_env(base_env, manifest, case)
        status = case.get("status", "pass")
        oracle = resolve_oracle(manifest, case)
        expected_path = resolve_path(manifest_dir, case.get("expected"))
        output_path = workdir / f"{name}.out.ll"
        snapshot_path = workdir / f"{name}.out.htypes"
        truth_path = workdir / f"{name}.truth.json"
        truth_text_path = workdir / f"{name}.truth.txt"
        log_path = workdir / f"{name}.log"

        if status == "skip":
            counters["skip"] += 1
            print(f"[SKIP ] {name}")
            continue

        cleanup_paths = [
            output_path,
            snapshot_path,
            truth_path,
            truth_text_path,
            workdir / f"{name}.input.ll",
            workdir / f"{name}.compare.config.json",
            workdir / f"{name}.compare.json",
            workdir / f"{name}.compare.txt",
            workdir / f"{name}.compare.md",
        ]
        for path in cleanup_paths:
            if path.exists():
                path.unlink()

        try:
            input_path, log_sections, prepared_ok = prepare_case_input(
                case=case,
                manifest=manifest,
                manifest_dir=manifest_dir,
                project_root=project_root,
                workdir=workdir,
                env=env,
            )
            prepared_truth_path, truth_sections, truth_ok = prepare_truth(
                case=case,
                oracle=oracle,
                manifest_dir=manifest_dir,
                project_root=project_root,
                workdir=workdir,
                env=env,
            )
            log_sections.extend(truth_sections)
        except Exception as exc:
            counters["fail"] += 1
            log_path.write_text(f"prepare exception: {exc}\n")
            print(f"[FAIL ] {name}")
            print(f"        log: {log_path}")
            continue

        if not prepared_ok or not truth_ok:
            write_log(log_path, log_sections)
            if status == "xfail":
                counters["xfail"] += 1
                reason = case.get("reason")
                suffix = f" ({reason})" if reason else ""
                print(f"[XFAIL] {name}{suffix}")
            else:
                counters["fail"] += 1
                print(f"[FAIL ] {name}")
                print(f"        log: {log_path}")
            continue

        command = [
            args.binary,
            str(input_path),
            "-o",
            str(output_path),
            *default_args,
            *case.get("args", []),
            "--dump-htypes",
            str(snapshot_path),
        ]

        process, section = run_command(title="notdec", command=command, cwd=project_root, env=env)
        log_sections.append(section)

        notdec_ok = notdec_command_succeeded(process, output_path, snapshot_path)
        compare_ok = False
        compare_details: dict = {}
        if notdec_ok:
            compare_ok, compare_sections, compare_details = compare_oracle(
                case=case,
                oracle=oracle,
                project_root=project_root,
                workdir=workdir,
                env=env,
                snapshot_path=snapshot_path,
                expected_path=expected_path,
                truth_path=prepared_truth_path,
            )
            log_sections.extend(compare_sections)

        write_log(log_path, log_sections)
        succeeded = notdec_ok and compare_ok

        if status == "pass":
            if succeeded:
                counters["pass"] += 1
                print(f"[PASS ] {name}")
                continue

            counters["fail"] += 1
            print(f"[FAIL ] {name}")
            print(f"        log: {log_path}")
            if oracle.get("kind") == "htype-snapshot" and notdec_ok and not compare_ok:
                print(f"        expected: {compare_details['expected']}")
                print(f"        actual:   {compare_details['actual']}")
            if oracle.get("kind") == "wasm-dwarf-compare" and notdec_ok and not compare_ok:
                print(f"        compare:  {compare_details['report_text']}")
                print(f"        detail:   {compare_details['report_markdown']}")
            continue

        if status == "xfail":
            if succeeded:
                counters["xpass"] += 1
                print(f"[XPASS] {name}")
                print(f"        log: {log_path}")
            else:
                counters["xfail"] += 1
                reason = case.get("reason")
                suffix = f" ({reason})" if reason else ""
                print(f"[XFAIL] {name}{suffix}")
            continue

        print(f"[FAIL ] {name}")
        print(f"        unknown status: {status}")
        counters["fail"] += 1

    print(
        "Summary: "
        f"{counters['pass']} passed, "
        f"{counters['xfail']} xfailed, "
        f"{counters['skip']} skipped, "
        f"{counters['xpass']} xpassed, "
        f"{counters['fail']} failed"
    )

    return 0 if counters["fail"] == 0 and counters["xpass"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
