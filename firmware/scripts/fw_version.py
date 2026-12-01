"""PlatformIO pre-build hook: injects MK_FW_VERSION from env or latest Git tag."""

import os
import subprocess

Import("env")  # noqa: F821 (provided by PlatformIO SCons)


def resolve_version(project_dir: str) -> str:
    val = os.environ.get("MK_FW_VERSION", "").strip()
    if val:
        return val[1:] if val.startswith("v") else val

    for cmd in (
        ["git", "describe", "--tags", "--exact-match"],
        ["git", "describe", "--tags", "--abbrev=0"],
    ):
        try:
            out = subprocess.check_output(
                cmd, cwd=project_dir, stderr=subprocess.DEVNULL, text=True
            ).strip()
            if out:
                return out[1:] if out.startswith("v") else out
        except Exception:
            pass
    return ""


ver = resolve_version(env.subst("$PROJECT_DIR"))
if ver:
    env.Append(CPPDEFINES=[("MK_FW_VERSION", env.StringifyMacro(ver))])
