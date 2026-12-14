#!/usr/bin/env python3
"""CORM dedicated release automation & pre-flight verification script.

Prevents version drift and missed release steps by keeping all version sources
synchronized and running the full CORM release gate suite before tagging.

Synchronized version sources:
  - CMakeLists.txt       : project(corm VERSION X.Y.Z ...)
  - include/corm/types.h : CORM_VERSION_{MAJOR,MINOR,PATCH,STRING}
  - CHANGELOG.md         : top section `## [X.Y.Z] - YYYY-MM-DD`

Subcommands:
  status   Show current version state, latest tag, and unreleased commits.
  prepare  Bump version in CMakeLists.txt & types.h and draft CHANGELOG.md.
  check    Fast static checks (version sync, ABI guard, hardcoded version
           leak scan, style layout, C++ headers, clang-format 19).
  verify   Full release gate: `check` + clean Release static & shared builds,
           ctest, `nm -D` export check, and CMake/pkg-config install smoke tests.
  commit   Run `verify`, commit `chore: release vX.Y.Z`, and optionally tag
           `vX.Y.Z` (never pushes automatically).
"""

from __future__ import annotations

import argparse
import datetime as dt
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CMAKE_FILE = ROOT / "CMakeLists.txt"
TYPES_FILE = ROOT / "include" / "corm" / "types.h"
CHANGELOG_FILE = ROOT / "CHANGELOG.md"
STRUCTURED_TEST_FILE = ROOT / "tests" / "test_structured_backend.c"
STYLE_SCRIPT = ROOT / "scripts" / "check_style_layout.py"

RELEASE_DEFAULT_FILES = frozenset(
    {
        "CMakeLists.txt",
        "include/corm/types.h",
        "CHANGELOG.md",
    }
)

SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)$")
CMAKE_VER_RE = re.compile(
    r"(project\s*\(\s*corm\b[^)]*?\bVERSION\s+)(\d+\.\d+\.\d+)",
    re.DOTALL,
)
CHANGELOG_HDR_RE = re.compile(r"^## \[(\d+\.\d+\.\d+)\][ \t]*-[ \t]*(\d{4}-\d{2}-\d{2})[ \t]*$", re.M)
HARDCODED_VER_RE = re.compile(
    r"""corm_version\s*\(\s*\)\s*,\s*"(\d+\.\d+\.\d+)"|"(\d+\.\d+\.\d+)"\s*,\s*corm_version\s*\(\s*\)"""
)
CONVENTIONAL_RE = re.compile(
    r"^(?P<type>feat|fix|refactor|perf|docs|chore|ci|test|style|build)"
    r"(?:\((?P<scope>[^)]+)\))?(?P<breaking>!)?:\s*(?P<desc>.+)$"
)
LEADING_EMOJI_RE = re.compile(r"^[^\w`\"'(]+")


@dataclass(frozen=True, order=True)
class Version:
    major: int
    minor: int
    patch: int

    @classmethod
    def parse(cls, text: str) -> "Version":
        m = SEMVER_RE.match(text.strip())
        if not m:
            raise ValueError(f"Invalid SemVer version: {text!r} (expected X.Y.Z)")
        return cls(int(m.group(1)), int(m.group(2)), int(m.group(3)))

    def bump(self, kind: str) -> "Version":
        if kind == "major":
            return Version(self.major + 1, 0, 0)
        if kind == "minor":
            return Version(self.major, self.minor + 1, 0)
        if kind == "patch":
            return Version(self.major, self.minor, self.patch + 1)
        raise ValueError(f"Unknown bump kind: {kind}")

    def __str__(self) -> str:
        return f"{self.major}.{self.minor}.{self.patch}"

    @property
    def tag(self) -> str:
        return f"v{self}"


def log(msg: str) -> None:
    print(f"[release] {msg}")


def ok(msg: str) -> None:
    print(f"[release] OK: {msg}")


def warn(msg: str) -> None:
    print(f"[release] WARN: {msg}", file=sys.stderr)


def fail(msg: str) -> None:
    print(f"[release] ERROR: {msg}", file=sys.stderr)


def run(
    cmd: list[str],
    *,
    cwd: Path = ROOT,
    capture: bool = False,
    check: bool = True,
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        text=True,
        capture_output=capture,
        check=check,
        env=merged_env,
    )


def git_capture(*args: str, check: bool = True) -> str:
    res = run(["git", *args], capture=True, check=check)
    return res.stdout.strip()


def read_cmake_version() -> Version:
    text = CMAKE_FILE.read_text(encoding="utf-8")
    m = CMAKE_VER_RE.search(text)
    if not m:
        raise RuntimeError(f"Could not find project(corm VERSION ...) in {CMAKE_FILE}")
    return Version.parse(m.group(2))


def read_types_version_and_abi(text: str | None = None) -> tuple[Version, str, int]:
    if text is None:
        text = TYPES_FILE.read_text(encoding="utf-8")

    def grab_int(macro: str) -> int:
        m = re.search(rf"^#define[ \t]+{macro}[ \t]+(\d+)[ \t]*$", text, re.M)
        if not m:
            raise RuntimeError(f"Missing #define {macro} in {TYPES_FILE}")
        return int(m.group(1))

    major = grab_int("CORM_VERSION_MAJOR")
    minor = grab_int("CORM_VERSION_MINOR")
    patch = grab_int("CORM_VERSION_PATCH")
    abi = grab_int("CORM_ABI_VERSION")
    m_str = re.search(r'^#define[ \t]+CORM_VERSION_STRING[ \t]+"([^"]+)"[ \t]*$', text, re.M)
    if not m_str:
        raise RuntimeError(f"Missing #define CORM_VERSION_STRING in {TYPES_FILE}")
    return Version(major, minor, patch), m_str.group(1), abi


def read_changelog_top() -> tuple[Version | None, str | None, str]:
    text = CHANGELOG_FILE.read_text(encoding="utf-8")
    matches = list(CHANGELOG_HDR_RE.finditer(text))
    if not matches:
        return None, None, ""
    first = matches[0]
    ver = Version.parse(first.group(1))
    date_str = first.group(2)
    start = first.end()
    end = matches[1].start() if len(matches) > 1 else len(text)
    return ver, date_str, text[start:end].strip()


def latest_version_tag() -> str | None:
    out = git_capture("tag", "--list", "v[0-9]*", "--sort=-v:refname", check=False)
    for line in out.splitlines():
        line = line.strip()
        if SEMVER_RE.match(line):
            return line
    return None


def tag_exists(tag: str) -> bool:
    res = run(["git", "rev-parse", "-q", "--verify", f"refs/tags/{tag}"], capture=True, check=False)
    return res.returncode == 0


def current_branch() -> str:
    return git_capture("branch", "--show-current", check=False)


def dirty_files() -> list[str]:
    res = run(["git", "status", "--porcelain"], capture=True, check=True)
    files: list[str] = []
    for line in res.stdout.splitlines():
        if len(line) < 4:
            continue
        path = line[3:].strip()
        if " -> " in path:
            path = path.split(" -> ", 1)[1]
        files.append(path)
    return files


def commits_since(ref: str | None) -> list[tuple[str, str]]:
    rev_range = f"{ref}..HEAD" if ref else "HEAD"
    out = git_capture("log", rev_range, "--no-merges", "--format=%h%x09%s", check=False)
    items: list[tuple[str, str]] = []
    for line in out.splitlines():
        if "\t" not in line:
            continue
        sha, subj = line.split("\t", 1)
        items.append((sha.strip(), subj.strip()))
    return items


def format_changelog_section(ver: Version, date_str: str, commits: list[tuple[str, str]]) -> str:
    groups: dict[str, list[str]] = {
        "Breaking Changes": [],
        "Added": [],
        "Changed": [],
        "Fixed": [],
        "Documentation": [],
        "Other": [],
    }
    for sha, subj in commits:
        m = CONVENTIONAL_RE.match(subj)
        if m:
            ctype = m.group("type")
            scope = m.group("scope")
            breaking = bool(m.group("breaking"))
            desc = LEADING_EMOJI_RE.sub("", m.group("desc")).strip()
            prefix = f"**{scope}**: " if scope else ""
            bullet = f"- {prefix}{desc} (`{sha}`)"
            if breaking:
                groups["Breaking Changes"].append(bullet)
            elif ctype == "feat":
                groups["Added"].append(bullet)
            elif ctype == "fix":
                groups["Fixed"].append(bullet)
            elif ctype in ("refactor", "perf"):
                groups["Changed"].append(bullet)
            elif ctype == "docs":
                groups["Documentation"].append(bullet)
            elif ctype in ("chore", "ci", "style", "test", "build"):
                groups["Other"].append(bullet)
        else:
            groups["Other"].append(f"- {subj} (`{sha}`)")

    lines = [f"## [{ver}] - {date_str}", ""]
    has_any = False
    for heading in ("Breaking Changes", "Added", "Changed", "Fixed", "Documentation", "Other"):
        if groups[heading]:
            has_any = True
            lines.append(f"### {heading}")
            lines.extend(groups[heading])
            lines.append("")
    if not has_any:
        lines.extend(["### Changed", "- TBD: summarize changes for this release", ""])
    return "\n".join(lines)


def update_cmake_version(ver: Version, dry_run: bool) -> bool:
    text = CMAKE_FILE.read_text(encoding="utf-8")
    new_text, count = CMAKE_VER_RE.subn(rf"\g<1>{ver}", text, count=1)
    if count != 1:
        raise RuntimeError(f"Failed to update project VERSION in {CMAKE_FILE}")
    if new_text == text:
        return False
    if not dry_run:
        CMAKE_FILE.write_text(new_text, encoding="utf-8")
    return True


def update_types_version(ver: Version, dry_run: bool) -> bool:
    text = TYPES_FILE.read_text(encoding="utf-8")
    replacements = [
        (r"^(#define[ \t]+CORM_VERSION_MAJOR[ \t]+)\d+[ \t]*$", rf"\g<1>{ver.major}"),
        (r"^(#define[ \t]+CORM_VERSION_MINOR[ \t]+)\d+[ \t]*$", rf"\g<1>{ver.minor}"),
        (r"^(#define[ \t]+CORM_VERSION_PATCH[ \t]+)\d+[ \t]*$", rf"\g<1>{ver.patch}"),
        (r'^(#define[ \t]+CORM_VERSION_STRING[ \t]+)"[^"]+"[ \t]*$', rf'\g<1>"{ver}"'),
    ]
    new_text = text
    for pattern, repl in replacements:
        new_text, cnt = re.subn(pattern, repl, new_text, count=1, flags=re.M)
        if cnt != 1:
            raise RuntimeError(f"Failed to update macro matching {pattern} in {TYPES_FILE}")
    if new_text == text:
        return False
    if not dry_run:
        TYPES_FILE.write_text(new_text, encoding="utf-8")
    return True


def update_changelog(ver: Version, date_str: str, commits: list[tuple[str, str]], dry_run: bool) -> bool:
    text = CHANGELOG_FILE.read_text(encoding="utf-8")
    if re.search(rf"^## \[{re.escape(str(ver))}\]\s*-", text, re.M):
        log(f"CHANGELOG.md already contains section [{ver}]; keeping existing entries")
        return False

    section = format_changelog_section(ver, date_str, commits)
    m = CHANGELOG_HDR_RE.search(text)
    if m:
        new_text = text[: m.start()] + section + "\n" + text[m.start() :]
    else:
        sep = "\n\n" if not text.endswith("\n\n") else ""
        new_text = text.rstrip("\n") + sep + section + "\n"
    if not dry_run:
        CHANGELOG_FILE.write_text(new_text, encoding="utf-8")
    return True


def check_version_consistency(*, strict_changelog: bool) -> tuple[bool, Version | None]:
    errors: list[str] = []
    try:
        cmake_ver = read_cmake_version()
    except RuntimeError as exc:
        fail(str(exc))
        return False, None

    try:
        types_ver, types_str, abi_ver = read_types_version_and_abi()
    except RuntimeError as exc:
        fail(str(exc))
        return False, None

    if str(types_ver) != types_str:
        errors.append(
            f"include/corm/types.h mismatch: MAJOR.MINOR.PATCH={types_ver} "
            f"!= CORM_VERSION_STRING={types_str!r}"
        )
    if cmake_ver != types_ver:
        errors.append(
            f"Version mismatch: CMakeLists.txt has {cmake_ver}, "
            f"include/corm/types.h has {types_ver}"
        )

    ch_ver, ch_date, ch_body = read_changelog_top()
    if ch_ver is None:
        errors.append("CHANGELOG.md has no `## [X.Y.Z] - YYYY-MM-DD` section")
    elif ch_ver != cmake_ver:
        errors.append(
            f"CHANGELOG.md top section is [{ch_ver}] ({ch_date}), expected [{cmake_ver}]"
        )
    elif strict_changelog:
        if not ch_body:
            errors.append(f"CHANGELOG.md section [{ch_ver}] is empty")
        if re.search(r"\b(TBD|TODO)\b", ch_body):
            errors.append(f"CHANGELOG.md section [{ch_ver}] still contains TBD/TODO placeholder")

    # Verify structured backend ABI assertion matches CORM_ABI_VERSION
    if STRUCTURED_TEST_FILE.exists():
        st_text = STRUCTURED_TEST_FILE.read_text(encoding="utf-8")
        m_abi = re.search(r"assert\s*\(\s*CORM_ABI_VERSION\s*==\s*(\d+)\s*\)", st_text)
        if m_abi and int(m_abi.group(1)) != abi_ver:
            errors.append(
                f"tests/test_structured_backend.c asserts CORM_ABI_VERSION == {m_abi.group(1)}, "
                f"but include/corm/types.h defines {abi_ver}"
            )

    # SemVer ABI guard against previous version tag
    prev_tag = latest_version_tag()
    if prev_tag:
        prev_ver = Version.parse(prev_tag)
        prev_types = git_capture("show", f"{prev_tag}:include/corm/types.h", check=False)
        if prev_types:
            try:
                _, _, prev_abi = read_types_version_and_abi(prev_types)
                if cmake_ver.major == prev_ver.major and abi_ver != prev_abi:
                    errors.append(
                        f"ABI break detected within major {cmake_ver.major}.x: "
                        f"CORM_ABI_VERSION changed {prev_abi} -> {abi_ver} since {prev_tag}"
                    )
                elif cmake_ver.major > prev_ver.major and abi_ver == prev_abi:
                    warn(
                        f"Major version bumped {prev_ver} -> {cmake_ver} without bumping "
                        f"CORM_ABI_VERSION (still {abi_ver}); confirm this is intentional"
                    )
            except RuntimeError:
                pass

    if errors:
        for err in errors:
            fail(err)
        return False, cmake_ver

    ok(
        f"Version sync passed: {cmake_ver} "
        f"(CMakeLists.txt == types.h == CHANGELOG.md, ABI v{abi_ver})"
    )
    return True, cmake_ver


def check_hardcoded_version_leaks() -> bool:
    scan_dirs = ["tests", ".github", "examples", "src", "include"]
    hits: list[str] = []
    for rel_dir in scan_dirs:
        base = ROOT / rel_dir
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            if path.suffix not in {".c", ".h", ".yml", ".yaml", ".sh", ".py"}:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for idx, line in enumerate(text.splitlines(), 1):
                if HARDCODED_VER_RE.search(line):
                    rel = path.relative_to(ROOT)
                    hits.append(f"{rel}:{idx}: {line.strip()}")
    if hits:
        fail("Hardcoded version comparison against corm_version() found (use CORM_VERSION_STRING):")
        for h in hits:
            print(f"  - {h}", file=sys.stderr)
        return False
    ok("Hardcoded version leak scan passed (0 literal corm_version() comparisons)")
    return True


def check_style_layout() -> bool:
    res = run([sys.executable, str(STYLE_SCRIPT)], capture=True, check=False)
    if res.returncode != 0:
        fail("Style layout check failed:")
        sys.stderr.write(res.stdout)
        sys.stderr.write(res.stderr)
        return False
    ok(res.stdout.strip())
    return True


def check_cpp_headers() -> bool:
    gxx = shutil.which("g++")
    if not gxx:
        fail("g++ not found; required for C++ public header compatibility check")
        return False
    headers = sorted((ROOT / "include" / "corm").glob("*.h"))
    for hdr in headers:
        res = run(
            [gxx, f"-I{ROOT / 'include'}", "-Wall", "-Wextra", "-fsyntax-only", "-xc++", str(hdr)],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail(f"C++ header check failed for {hdr.relative_to(ROOT)}:")
            sys.stderr.write(res.stderr)
            return False
    ok(f"C++ public header check passed ({len(headers)} headers)")
    return True


def collect_format_files() -> list[str]:
    patterns = [
        "src/**/*.c",
        "src/**/*.h",
        "include/corm/*.h",
        "tests/**/*.c",
        "examples/**/*.c",
        "tools/**/*.c",
        "tools/**/*.h",
        "fuzzers/**/*.c",
        "benchmark/**/*.c",
        "benchmark/**/*.h",
    ]
    found: set[str] = set()
    for pat in patterns:
        for p in glob.glob(str(ROOT / pat), recursive=True):
            rel = os.path.relpath(p, ROOT)
            found.add(rel)
    return sorted(found)


def detect_clang_format_19() -> list[str] | None:
    for candidate in ("clang-format-19", "clang-format"):
        exe = shutil.which(candidate)
        if not exe:
            continue
        res = run([exe, "--version"], capture=True, check=False)
        if res.returncode == 0 and re.search(r"\bversion\s+19\.", res.stdout):
            return [exe]
    docker = shutil.which("docker")
    if docker:
        probe = run(
            [docker, "image", "inspect", "ghcr.io/jidicula/clang-format:19"],
            capture=True,
            check=False,
        )
        if probe.returncode == 0:
            return [
                docker,
                "run",
                "--rm",
                "--entrypoint",
                "clang-format",
                "-v",
                f"{ROOT}:/work",
                "-w",
                "/work",
                "ghcr.io/jidicula/clang-format:19",
            ]
    return None


def check_clang_format_19(files: list[str] | None = None) -> bool:
    cmd_prefix = detect_clang_format_19()
    if not cmd_prefix:
        fail(
            "clang-format 19 not found (checked clang-format-19, clang-format v19, "
            "and local docker image ghcr.io/jidicula/clang-format:19)"
        )
        return False
    target_files = files if files is not None else collect_format_files()
    if not target_files:
        ok("clang-format 19 check passed (0 files)")
        return True
    res = run(
        [*cmd_prefix, "--dry-run", "-Werror", "--style=file", *target_files],
        capture=True,
        check=False,
    )
    if res.returncode != 0:
        fail("clang-format 19 check failed:")
        sys.stderr.write(res.stderr or res.stdout)
        return False
    ok(f"clang-format 19 check passed ({len(target_files)} files)")
    return True


def verify_static_and_shared_builds(expected_ver: Version, *, skip_shared: bool) -> bool:
    jobs = str(os.cpu_count() or 4)
    with tempfile.TemporaryDirectory(prefix="corm-release-verify-") as tmp:
        tmp_path = Path(tmp)

        # 1. Clean Release static build + full ctest
        static_build = tmp_path / "build-static"
        log("Running clean Release static build + ctest...")
        res = run(
            [
                "cmake",
                "-S",
                str(ROOT),
                "-B",
                str(static_build),
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCORM_BUILD_TESTS=ON",
                "-DCORM_BUILD_EXAMPLES=ON",
            ],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Static CMake configure failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        res = run(
            ["cmake", "--build", str(static_build), "--parallel", jobs],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Static build failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        res = run(
            ["ctest", "--test-dir", str(static_build), "--output-on-failure", "--timeout", "60"],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Static ctest failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False
        ok("Release static build + ctest passed")

        if skip_shared:
            return True

        # 2. Clean Release shared build + ctest + symbol visibility + install smoke test
        shared_build = tmp_path / "build-shared"
        stage_dir = tmp_path / "stage"
        consumer_dir = tmp_path / "consumer"
        log("Running Release shared library build, symbol export & install smoke test...")

        res = run(
            [
                "cmake",
                "-S",
                str(ROOT),
                "-B",
                str(shared_build),
                "-DCMAKE_BUILD_TYPE=Release",
                "-DBUILD_SHARED_LIBS=ON",
                "-DCORM_WITH_SQLITE3=ON",
                "-DCORM_WITH_MYSQL=OFF",
                "-DCORM_WITH_POSTGRES=OFF",
                "-DCORM_WITH_MONGODB=OFF",
                "-DCORM_WITH_ORACLE=OFF",
                "-DCORM_WITH_REDIS=OFF",
                "-DCORM_BUILD_TESTS=ON",
                "-DCORM_BUILD_EXAMPLES=OFF",
            ],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Shared CMake configure failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        res = run(
            ["cmake", "--build", str(shared_build), "--parallel", jobs],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Shared build failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        res = run(
            ["ctest", "--test-dir", str(shared_build), "--output-on-failure", "--timeout", "60"],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("Shared ctest failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        # Exported symbol visibility check (matches .github/workflows/ci.yml)
        so_path = shared_build / "libcorm.so"
        if so_path.exists() and shutil.which("nm"):
            nm_res = run(["nm", "-D", "--defined-only", str(so_path)], capture=True, check=False)
            if nm_res.returncode != 0:
                fail("nm -D check failed")
                return False
            bad_syms: list[str] = []
            for line in nm_res.stdout.splitlines():
                if re.search(r" [TDRBGS] ", line) and not re.search(
                    r" (corm_|_init$|_fini$|__bss_start$|_edata$|_end$)", line
                ):
                    bad_syms.append(line.strip())
            if bad_syms:
                fail("Non-corm_* symbols exported from libcorm.so:")
                for s in bad_syms:
                    print(f"  - {s}", file=sys.stderr)
                return False
            ok("Shared library symbol visibility check passed (only corm_* exported)")

        # Install & verify corm.pc version + external CMake consumer smoke test
        res = run(
            ["cmake", "--install", str(shared_build), "--prefix", str(stage_dir)],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("cmake --install failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        pc_files = list(stage_dir.rglob("corm.pc"))
        if not pc_files:
            fail("Installed corm.pc not found")
            return False
        pc_text = pc_files[0].read_text(encoding="utf-8")
        if f"Version: {expected_ver}" not in pc_text:
            fail(f"Installed corm.pc missing 'Version: {expected_ver}'")
            return False

        consumer_dir.mkdir(parents=True)
        (consumer_dir / "CMakeLists.txt").write_text(
            f"cmake_minimum_required(VERSION 3.10)\n"
            f"project(corm_consumer C)\n"
            f"set(CMAKE_C_STANDARD 11)\n"
            f"find_package(corm {expected_ver.major}.{expected_ver.minor} CONFIG REQUIRED)\n"
            f"add_executable(consumer main.c)\n"
            f"target_link_libraries(consumer PRIVATE corm::corm)\n",
            encoding="utf-8",
        )
        (consumer_dir / "main.c").write_text(
            '#include "corm/corm.h"\n'
            "#include <assert.h>\n"
            "#include <string.h>\n"
            "int main(void) {\n"
            f'    assert(strcmp(corm_version(), "{expected_ver}") == 0);\n'
            "    assert(strcmp(corm_version(), CORM_VERSION_STRING) == 0);\n"
            "    assert(corm_init() == CORM_OK);\n"
            "    corm_t* db = NULL;\n"
            '    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);\n'
            "    assert(corm_check_abi(db) == CORM_OK);\n"
            "    assert(corm_ping(db) == CORM_OK);\n"
            "    assert(corm_close(db) == CORM_OK);\n"
            "    return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        consumer_build = consumer_dir / "build"
        res = run(
            [
                "cmake",
                "-S",
                str(consumer_dir),
                "-B",
                str(consumer_build),
                f"-DCMAKE_PREFIX_PATH={stage_dir}",
            ],
            capture=True,
            check=False,
        )
        if res.returncode != 0:
            fail("External consumer CMake configure failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False
        res = run(["cmake", "--build", str(consumer_build)], capture=True, check=False)
        if res.returncode != 0:
            fail("External consumer build failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False
        res = run([str(consumer_build / "consumer")], capture=True, check=False)
        if res.returncode != 0:
            fail("External consumer smoke test failed:")
            sys.stderr.write(res.stdout + res.stderr)
            return False

        pkg_cfg = shutil.which("pkg-config")
        cc = shutil.which("gcc") or shutil.which("cc")
        if pkg_cfg and cc:
            pc_dir = str(pc_files[0].parent)
            lib_dir = str(pc_files[0].parent.parent)
            pc_env = {"PKG_CONFIG_PATH": pc_dir}
            flags_res = run(
                [pkg_cfg, "--cflags", "--libs", "corm"],
                capture=True,
                check=False,
                env=pc_env,
            )
            if flags_res.returncode != 0:
                fail("pkg-config --cflags --libs corm failed:")
                sys.stderr.write(flags_res.stderr)
                return False
            pc_bin = consumer_dir / "pc_consumer"
            compile_res = run(
                [
                    cc,
                    "-std=c11",
                    str(consumer_dir / "main.c"),
                    *flags_res.stdout.split(),
                    f"-Wl,-rpath,{lib_dir}",
                    "-o",
                    str(pc_bin),
                ],
                capture=True,
                check=False,
            )
            if compile_res.returncode != 0:
                fail("pkg-config consumer compile failed:")
                sys.stderr.write(compile_res.stderr)
                return False
            run_res = run([str(pc_bin)], capture=True, check=False)
            if run_res.returncode != 0:
                fail("pkg-config consumer smoke test failed:")
                sys.stderr.write(run_res.stdout + run_res.stderr)
                return False

        ok(
            f"Shared install, corm.pc (Version: {expected_ver}), "
            "CMake & pkg-config consumer smoke tests passed"
        )
    return True


def cmd_status(_args: argparse.Namespace) -> int:
    cmake_ver = read_cmake_version()
    types_ver, types_str, abi_ver = read_types_version_and_abi()
    ch_ver, ch_date, _ = read_changelog_top()
    prev_tag = latest_version_tag()
    branch = current_branch() or "(detached)"
    dirty = dirty_files()
    unreleased = commits_since(prev_tag)

    print(f"Branch            : {branch}")
    print(f"Working tree      : {'clean' if not dirty else f'{len(dirty)} modified file(s)'}")
    print(f"CMakeLists.txt    : {cmake_ver}")
    print(f"types.h           : {types_ver} (CORM_VERSION_STRING={types_str!r}, ABI={abi_ver})")
    print(f"CHANGELOG.md top  : {ch_ver} ({ch_date})" if ch_ver else "CHANGELOG.md top  : <none>")
    print(f"Latest git tag    : {prev_tag or '<none>'}")
    print(f"Unreleased commits: {len(unreleased)}")
    for sha, subj in unreleased[:20]:
        print(f"  - {sha} {subj}")
    if len(unreleased) > 20:
        print(f"  ... and {len(unreleased) - 20} more")
    return 0


def cmd_prepare(args: argparse.Namespace) -> int:
    branch = current_branch()
    if not args.allow_branch and not args.dry_run and branch not in ("master", "main"):
        fail(f"Refusing to prepare release on branch {branch!r} (pass --allow-branch to override)")
        return 1

    dirty = dirty_files()
    if dirty and not args.allow_dirty and not args.dry_run:
        fail("Working tree is dirty; commit/stash changes first (or pass --allow-dirty):")
        for f in dirty:
            print(f"  - {f}", file=sys.stderr)
        return 1

    cur_ver = read_cmake_version()
    if args.version in ("major", "minor", "patch"):
        target_ver = cur_ver.bump(args.version)
    else:
        try:
            target_ver = Version.parse(args.version)
        except ValueError as exc:
            fail(str(exc))
            return 1

    if target_ver <= cur_ver:
        fail(f"Target version {target_ver} must be greater than current version {cur_ver}")
        return 1

    if tag_exists(target_ver.tag):
        fail(f"Git tag {target_ver.tag} already exists")
        return 1

    try:
        dt.date.fromisoformat(args.date)
    except ValueError:
        fail(f"Invalid --date {args.date!r}; expected YYYY-MM-DD")
        return 1

    prev_tag = latest_version_tag()
    commits = commits_since(prev_tag)
    if not commits:
        warn(f"No commits found since {prev_tag or 'initial commit'}")

    mode = "[DRY-RUN] " if args.dry_run else ""
    log(f"{mode}Preparing release {cur_ver} -> {target_ver} (date: {args.date})")

    changed_cmake = update_cmake_version(target_ver, args.dry_run)
    changed_types = update_types_version(target_ver, args.dry_run)
    changed_changelog = update_changelog(target_ver, args.date, commits, args.dry_run)

    print("")
    print(f"{mode}Release files updated:")
    print(f"  - CMakeLists.txt       : {'updated' if changed_cmake else 'unchanged'} ({target_ver})")
    print(f"  - include/corm/types.h : {'updated' if changed_types else 'unchanged'} ({target_ver})")
    print(
        f"  - CHANGELOG.md         : {'inserted draft' if changed_changelog else 'kept existing'}"
    )
    if args.dry_run:
        print("\nDraft CHANGELOG.md section preview:\n")
        print(format_changelog_section(target_ver, args.date, commits))
    else:
        print("\nNext steps:")
        print(f"  1. Review and polish the [{target_ver}] section in CHANGELOG.md")
        print("  2. Run full release gates : ./scripts/release.py verify")
        print(f"  3. Commit & tag locally   : ./scripts/release.py commit --tag")
    return 0


def run_static_checks(*, strict_changelog: bool, skip_format: bool) -> tuple[bool, Version | None]:
    all_ok = True
    ver_ok, ver = check_version_consistency(strict_changelog=strict_changelog)
    all_ok &= ver_ok
    all_ok &= check_hardcoded_version_leaks()
    all_ok &= check_style_layout()
    all_ok &= check_cpp_headers()
    if not skip_format:
        all_ok &= check_clang_format_19()
    return all_ok, ver


def cmd_check(args: argparse.Namespace) -> int:
    passed, _ = run_static_checks(
        strict_changelog=args.strict_changelog,
        skip_format=args.skip_format,
    )
    return 0 if passed else 1


def cmd_verify(args: argparse.Namespace) -> int:
    passed, ver = run_static_checks(
        strict_changelog=True,
        skip_format=args.skip_format,
    )
    if not passed or ver is None:
        return 1
    if not args.skip_build:
        if not verify_static_and_shared_builds(ver, skip_shared=args.skip_shared):
            return 1
    ok(f"All release verification gates PASSED for v{ver}")
    return 0


def cmd_commit(args: argparse.Namespace) -> int:
    branch = current_branch()
    if not args.allow_branch and branch not in ("master", "main"):
        fail(f"Refusing to cut release on branch {branch!r} (pass --allow-branch to override)")
        return 1

    dirty = dirty_files()
    if not dirty:
        fail("No modified release files to commit (run `./scripts/release.py prepare ...` first)")
        return 1

    extra = [f for f in dirty if f not in RELEASE_DEFAULT_FILES]
    if extra and not args.allow_extra_files:
        fail("Unexpected modified files outside release set (pass --allow-extra-files to include):")
        for f in extra:
            print(f"  - {f}", file=sys.stderr)
        return 1

    if not args.skip_verify:
        v_args = argparse.Namespace(
            skip_format=args.skip_format,
            skip_build=args.skip_build,
            skip_shared=args.skip_shared,
        )
        if cmd_verify(v_args) != 0:
            return 1

    ver = read_cmake_version()
    if args.tag and tag_exists(ver.tag):
        fail(f"Git tag {ver.tag} already exists")
        return 1

    files_to_stage = sorted(dirty) if args.allow_extra_files else sorted(
        f for f in dirty if f in RELEASE_DEFAULT_FILES
    )
    run(["git", "add", *files_to_stage])
    run(["git", "commit", "-m", f"chore: release {ver.tag}"])
    ok(f"Created commit: chore: release {ver.tag}")

    if args.tag:
        tag_cmd = ["git", "tag", "-s" if args.sign else "-a", ver.tag, "-m", f"Release {ver.tag}"]
        run(tag_cmd)
        ok(f"Created git tag: {ver.tag}")

    print("\nRelease ready locally (not pushed). Push manually after final review:")
    print(f"  git push origin {branch or 'master'}")
    if args.tag:
        print(f"  git push origin {ver.tag}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="release.py",
        description="CORM release preparation, verification, and local commit/tag tool.",
    )
    sub = p.add_subparsers(dest="command", required=True)

    sp_status = sub.add_parser("status", help="Show version state and unreleased commits")
    sp_status.set_defaults(func=cmd_status)

    sp_prep = sub.add_parser(
        "prepare",
        help="Bump version in CMakeLists.txt & include/corm/types.h and draft CHANGELOG.md",
    )
    sp_prep.add_argument(
        "version",
        help="Target SemVer (e.g. 1.1.0) or bump keyword: patch | minor | major",
    )
    sp_prep.add_argument(
        "--date",
        default=dt.date.today().isoformat(),
        help="Release date in YYYY-MM-DD (default: today)",
    )
    sp_prep.add_argument("--dry-run", action="store_true", help="Preview changes without writing")
    sp_prep.add_argument(
        "--allow-dirty", action="store_true", help="Allow running with uncommitted changes"
    )
    sp_prep.add_argument(
        "--allow-branch", action="store_true", help="Allow running outside master/main"
    )
    sp_prep.set_defaults(func=cmd_prepare)

    sp_check = sub.add_parser("check", help="Run fast static release checks (no build)")
    sp_check.add_argument(
        "--strict-changelog",
        action="store_true",
        help="Fail if top CHANGELOG section is empty or contains TBD/TODO",
    )
    sp_check.add_argument(
        "--skip-format", action="store_true", help="Skip clang-format 19 check"
    )
    sp_check.set_defaults(func=cmd_check)

    sp_verify = sub.add_parser(
        "verify",
        help="Run full release gates (static checks + clean static/shared build + install smoke)",
    )
    sp_verify.add_argument("--skip-format", action="store_true", help="Skip clang-format 19 check")
    sp_verify.add_argument("--skip-build", action="store_true", help="Skip CMake build & ctest")
    sp_verify.add_argument(
        "--skip-shared", action="store_true", help="Skip shared library & install smoke test"
    )
    sp_verify.set_defaults(func=cmd_verify)

    sp_commit = sub.add_parser(
        "commit",
        help="Verify release gates, create `chore: release vX.Y.Z` commit, and optionally tag",
    )
    sp_commit.add_argument("--tag", action="store_true", help="Also create annotated tag vX.Y.Z")
    sp_commit.add_argument("--sign", action="store_true", help="GPG-sign the git tag (-s)")
    sp_commit.add_argument(
        "--allow-branch", action="store_true", help="Allow running outside master/main"
    )
    sp_commit.add_argument(
        "--allow-extra-files",
        action="store_true",
        help="Allow committing modified files beyond CMakeLists.txt/types.h/CHANGELOG.md",
    )
    sp_commit.add_argument("--skip-verify", action="store_true", help="Skip pre-commit verify")
    sp_commit.add_argument("--skip-format", action="store_true", help="Skip clang-format 19 check")
    sp_commit.add_argument("--skip-build", action="store_true", help="Skip build checks")
    sp_commit.add_argument("--skip-shared", action="store_true", help="Skip shared build check")
    sp_commit.set_defaults(func=cmd_commit)

    return p


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
