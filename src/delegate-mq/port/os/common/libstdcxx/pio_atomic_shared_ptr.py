"""PlatformIO extraScript for DelegateMQ (referenced by library.json).

Applies -D__GTHREADS=1 and DelegateMQ's <sys/single_threaded.h> shim to the
global build environment (so every C++ file in the firmware image -- both
DelegateMQ and user/application code -- uses atomic std::shared_ptr refcounts)
when building a DelegateMQ RTOS port with arm-none-eabi-g++.

No-op on bare-metal builds (DMQ_THREAD_NONE / no RTOS macro), ESP-IDF
(xtensa/riscv toolchains already build libstdc++ with gthreads), and native
desktop builds.
"""

import inspect
import os

Import("env")
try:
    Import("projenv")
except Exception:
    projenv = None

RTOS_DEFINES = {
    "DMQ_THREAD_FREERTOS",
    "DMQ_THREAD_THREADX",
    "DMQ_THREAD_ZEPHYR",
    "DMQ_THREAD_CMSIS_RTOS2",
    "DMQ_THREAD_NUTTX",
}


def _collect_defines(e):
    names = set()
    if e is None:
        return names
    for item in e.get("CPPDEFINES", []):
        if isinstance(item, (tuple, list)) and item:
            names.add(str(item[0]))
        else:
            names.add(str(item).split("=", 1)[0])
    for flag in e.get("BUILD_FLAGS", []):
        s = str(flag)
        if s.startswith("-D"):
            names.add(s[2:].split("=", 1)[0])
    for flag in e.get("CXXFLAGS", []):
        s = str(flag)
        if s.startswith("-D"):
            names.add(s[2:].split("=", 1)[0])
    return names


def _is_arm_none_eabi(e):
    cxx = str(e.get("CXX", "") or "")
    cc = str(e.get("CC", "") or "")
    return ("arm-none-eabi" in cxx) or ("arm-none-eabi" in cc)


def _apply(target_env, shim_dir):
    if target_env is None:
        return
    if shim_dir not in target_env.get("CPPPATH", []):
        target_env.Prepend(CPPPATH=[shim_dir])
    cxxflags = [str(f) for f in target_env.get("CXXFLAGS", [])]
    if "-D__GTHREADS=1" not in cxxflags and "-D__GTHREADS" not in cxxflags:
        target_env.Append(CXXFLAGS=["-D__GTHREADS=1"])


all_defines = _collect_defines(env) | _collect_defines(projenv)
if _is_arm_none_eabi(env) and (all_defines & RTOS_DEFINES):
    # SCons exec()s extraScripts without __file__; inspect.getfile() resolves
    # this script's real path reliably on every PlatformIO / SCons version.
    script_path = inspect.getfile(inspect.currentframe())
    shim_dir = os.path.dirname(os.path.abspath(script_path))
    # Apply to library env, project env, and global DefaultEnvironment so
    # every C++ translation unit in the image compiles with _S_atomic.
    _apply(env, shim_dir)
    _apply(projenv, shim_dir)
    try:
        global_env = DefaultEnvironment()
        _apply(global_env, shim_dir)
    except Exception:
        pass
