#!/usr/bin/env python3
import hashlib
import os
import sys
import glob
import platform
import shutil
import subprocess
import tomllib

from recomplauncher import stage_manifest


def detect_preset(build_type="release"):
    os_name = platform.system()
    arch = platform.machine().lower()

    if os_name == "Linux":
        os_id = "linux"
    elif os_name == "Windows":
        os_id = "win"
    elif os_name == "Darwin":
        os_id = "mac"
    else:
        raise RuntimeError(f"Unsupported OS: {os_name}")

    if arch in ("x86_64", "amd64"):
        arch_id = "amd64"
    elif arch in ("aarch64", "arm64"):
        arch_id = "arm64"
    else:
        raise RuntimeError(f"Unsupported architecture: {arch}")

    return f"{os_id}-{arch_id}-{build_type}"


def check_deps():
    missing = [dep for dep in ("cmake", "ninja") if shutil.which(dep) is None]
    if missing:
        print(f"error: missing required tool(s): {', '.join(missing)}", file=sys.stderr)
        sys.exit(1)


def find_clangxx():
    # Versioned binaries (clang++-20, clang++-22, …) only exist on Linux.
    if platform.system() != "Windows":
        for version in range(30, 17, -1):
            if shutil.which(f"clang++-{version}"):
                return f"clang++-{version}"
    if shutil.which("clang++"):
        return "clang++"
    print("error: no clang++ compiler found in PATH", file=sys.stderr)
    sys.exit(1)


def run(args, check=True, **kwargs):
    print(f"+ {' '.join(str(a) for a in args)}")
    result = subprocess.run(args, **kwargs)
    if result.returncode != 0 and check:
        sys.exit(result.returncode)
    return result


def load_manifest(path):
    with open(path, "rb") as f:
        return tomllib.load(f)


def compute_codegen_hash(manifest, manifest_path):
    """Hash every input that determines codegen output."""
    h = hashlib.sha256()

    # 1. XEX binary
    xex_path = manifest["entrypoint"]["file_path"]
    with open(xex_path, "rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)

    # 1b. Title-update delta patch, if staged. Codegen analyses base+patch, so the
    #     patch is a codegen input; including it makes the stamp flip between
    #     vanilla and --tu builds and re-runs codegen when the TU changes.
    xexp_path = xex_path + "p"
    if os.path.exists(xexp_path):
        with open(xexp_path, "rb") as f:
            while chunk := f.read(1 << 20):
                h.update(chunk)

    # 2. Include files (e.g. nocturnerecomp_config.toml)
    for inc in manifest["entrypoint"].get("includes", []):
        with open(inc, "rb") as f:
            h.update(f.read())

    # 3. Manifest itself, with sdk_version normalized out (codegen re-stamps it,
    #    build.py blanks it again — either way the hash must be stable).
    with open(manifest_path, "r") as f:
        for line in f:
            if not line.startswith("sdk_version"):
                h.update(line.encode())

    # 4. SDK identity
    sdk_version_file = os.path.join(os.path.dirname(manifest_path), ".sdk-version")
    if os.path.exists(sdk_version_file):
        with open(sdk_version_file, "rb") as f:
            h.update(f.read())

    return h.hexdigest()


# macOS has no Vulkan of its own, so the SDK's CMake stages a loader, MoltenVK
# and the driver manifest into <build dir>/vulkan (rexglue_helpers.cmake). The
# manifest is the only way the loader finds a driver: without it vkCreateInstance
# returns VK_ERROR_INCOMPATIBLE_DRIVER even with libMoltenVK.dylib right there.
VULKAN_RUNTIME_DIR = "vulkan"


ANDROID_JNI_DIR = os.path.join("android", "app", "jniLibs", "arm64-v8a")


def lib_extension():
    # macOS shared libraries are .dylib, not .so. Treating them as .so meant the
    # SDK runtime libraries were neither deployed next to the built binary nor
    # picked up by --package, so a mac archive shipped without librexruntime and
    # dyld aborted the launch on a missing @rpath library.
    if platform.system() == "Windows":
        return ".dll"
    if platform.system() == "Darwin":
        return ".dylib"
    return ".so"


def ndk_dir():
    ndk = os.environ.get("ANDROID_NDK_HOME")
    if not ndk:
        print("error: --android needs ANDROID_NDK_HOME set to the Android NDK", file=sys.stderr)
        sys.exit(1)
    if not os.path.exists(os.path.join(ndk, "build", "cmake", "android.toolchain.cmake")):
        print(f"error: no Android NDK at '{ndk}'", file=sys.stderr)
        sys.exit(1)
    return ndk.replace("\\", "/")


def use_host_rexglue(rexglue, android_sdk_dir):
    """Ninja re-invokes codegen through the target SDK's rexglue, which is an
    arm64 binary, so put the host one in its place."""
    bin_dir = os.path.join(android_sdk_dir, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    # CMake looks for the extensionless name, while cmd.exe only resolves it
    # when the .exe is there too.
    for name in {"rexglue", os.path.basename(rexglue)}:
        dst = os.path.join(bin_dir, name)
        print(f"+ cp {rexglue} {dst}")
        shutil.copy2(rexglue, dst)


def host_sdk_env(sdk_dir):
    """Environment in which the copied host rexglue finds its runtime library."""
    env = os.environ.copy()
    dirs = [os.path.abspath(os.path.join(sdk_dir, d)) for d in ("bin", "lib")]
    var = "PATH" if platform.system() == "Windows" else "LD_LIBRARY_PATH"
    if env.get(var):
        dirs.append(env[var])
    env[var] = os.pathsep.join(dirs)
    return env


def stage_android_libs(build_dir):
    """Copy the built libraries where Gradle packages them from."""
    os.makedirs(ANDROID_JNI_DIR, exist_ok=True)
    # Release and RelWithDebInfo runtimes have different names, and the app
    # would load a leftover of the other one.
    for name in os.listdir(ANDROID_JNI_DIR):
        if name.startswith(("librexruntime", "libTracyClient")):
            os.remove(os.path.join(ANDROID_JNI_DIR, name))
    for name in sorted(os.listdir(build_dir)):
        if name.endswith(".so") and not name.startswith("librexgpu-"):
            src = os.path.join(build_dir, name)
            print(f"+ cp {src} {ANDROID_JNI_DIR}")
            shutil.copy2(src, ANDROID_JNI_DIR)


def do_package(name, project_name, is_windows):
    import zipfile
    import tarfile

    pkg_dir = "pkg"
    os.makedirs(pkg_dir, exist_ok=True)
    stage_manifest(pkg_dir, is_windows)

    exe = f"{project_name}.exe" if is_windows else project_name
    lib_suffix = lib_extension()
    candidates = [exe] + \
        sorted(f for f in os.listdir(".") if f.endswith(lib_suffix))
    for src in candidates:
        if os.path.isfile(src):
            print(f"+ cp {src} {pkg_dir}/")
            shutil.copy2(src, pkg_dir)

    # The only directory in the payload, and only on macOS. Shipping the dylibs
    # without it is what left a mac build unable to create a Vulkan instance.
    if os.path.isdir(VULKAN_RUNTIME_DIR):
        print(f"+ cp -r {VULKAN_RUNTIME_DIR} {pkg_dir}/")
        shutil.copytree(VULKAN_RUNTIME_DIR, os.path.join(pkg_dir, VULKAN_RUNTIME_DIR),
                        dirs_exist_ok=True)

    if is_windows:
        archive_path = f"{name}.zip"
        print(f"+ zip {archive_path}")
        with zipfile.ZipFile(archive_path, "w", zipfile.ZIP_DEFLATED) as zf:
            for f in sorted(os.listdir(pkg_dir)):
                zf.write(os.path.join(pkg_dir, f), f)
    else:
        archive_path = f"{name}.tar.gz"
        print(f"+ tar {archive_path}")
        with tarfile.open(archive_path, "w:gz") as tf:
            # add() recurses into directories, which is what carries vulkan/.
            for f in sorted(os.listdir(pkg_dir)):
                tf.add(os.path.join(pkg_dir, f), arcname=f)

    github_env = os.environ.get("GITHUB_ENV")
    if github_env:
        with open(github_env, "a") as fh:
            fh.write(f"ARTIFACT_PATH={archive_path}\n")
            fh.write(f"ARTIFACT_NAME={name}\n")


def parse_args():
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument("--sdk-dir", default="sdk", help="Path to the ReXGlue SDK (default: sdk)")
    p.add_argument("--package", metavar="NAME", help="Package built output into NAME.zip (Windows) or NAME.tar.gz (Linux); skips the build")
    p.add_argument("--release", action="store_true", help="Build an optimized release without debug symbols (uses the release CMake preset); default is RelWithDebInfo")
    p.add_argument("--android", action="store_true", help=f"Cross-compile for Android (arm64) and stage the libraries into {ANDROID_JNI_DIR} for Gradle; needs ANDROID_NDK_HOME")
    p.add_argument("--android-sdk-dir", default=os.path.join("sdk", "android-arm64"), help="Path to the Android ReXGlue SDK, used with --android (default: sdk/android-arm64)")
    p.add_argument("--force-codegen", action="store_true", help="Force codegen even if inputs are unchanged")
    p.add_argument("--strict-codegen", action="store_true", help="Abort the build if codegen returns a non-zero exit code")
    return p.parse_args()


def main():
    args = parse_args()

    script_dir = os.path.dirname(os.path.abspath(__file__))
    root = os.path.normpath(os.path.join(script_dir, ".."))
    os.chdir(root)

    is_windows = platform.system() == "Windows"

    manifests = glob.glob("*_manifest.toml")
    if len(manifests) != 1:
        print(
            f"error: expected exactly one *_manifest.toml in the repo root, "
            f"found: {manifests if manifests else 'none'}",
            file=sys.stderr,
        )
        sys.exit(1)
    manifest_path = manifests[0]
    manifest = load_manifest(manifest_path)
    project_name = manifest["project"]["name"]

    if args.package:
        do_package(args.package, project_name, is_windows)
        return

    ndk = ndk_dir() if args.android else None

    sdk_dir = args.sdk_dir
    rexglue = os.path.join(sdk_dir, "bin", "rexglue.exe" if is_windows else "rexglue")

    if not os.path.exists(rexglue):
        print(f"SDK not found at '{sdk_dir}' — downloading pinned version...")
        run([sys.executable, os.path.join(script_dir, "download-sdk.py"), os.path.abspath(sdk_dir), "--pinned"])

    android_sdk_dir = os.path.abspath(args.android_sdk_dir).replace("\\", "/")
    if args.android and not os.path.isdir(os.path.join(android_sdk_dir, "lib")):
        print(f"Android SDK not found at '{android_sdk_dir}', downloading pinned version...")
        run([sys.executable, os.path.join(script_dir, "download-sdk.py"), android_sdk_dir,
             "--pinned", "--platform", "android-arm64"])

    xex_path = manifest["entrypoint"]["file_path"]

    if not os.path.exists(xex_path):
        print(f"error: XEX not found at '{xex_path}' — place the game's default.xex there before building", file=sys.stderr)
        sys.exit(1)

    check_deps()

    build_type = "release" if args.release else "relwithdebinfo"
    preset = f"android-arm64-{build_type}" if args.android else detect_preset(build_type)
    exe_name = f"{project_name}.exe" if is_windows else project_name
    build_dir = os.path.join("out", "build", preset)
    build_output = os.path.join(build_dir, exe_name)

    cmake_configure_args = [f"-DPython3_EXECUTABLE={sys.executable}"]
    if args.android:
        cmake_configure_args += [
            f"-DCMAKE_ANDROID_NDK={ndk}",
            f"-DCMAKE_PREFIX_PATH={android_sdk_dir}",
            f"-DCMAKE_FIND_ROOT_PATH={android_sdk_dir}",
        ]
    else:
        cmake_configure_args += [
            f"-DCMAKE_PREFIX_PATH={sdk_dir}",
            f"-DCMAKE_CXX_COMPILER={find_clangxx()}",
        ]
    if shutil.which("sccache"):
        cmake_configure_args += [
            "-DCMAKE_CXX_COMPILER_LAUNCHER=sccache",
        ]

    lib_suffix = lib_extension()
    to_remove = [] if args.android else \
        [exe_name] + [f for f in os.listdir(".") if f.endswith(lib_suffix)]
    for name in to_remove:
        if os.path.isfile(name):
            print(f"+ rm {name}")
            os.remove(name)

    stamp_path = os.path.join("out", "codegen.stamp")
    new_hash = compute_codegen_hash(load_manifest(manifest_path), manifest_path)
    generated_present = os.path.exists(os.path.join("generated", "sources.cmake"))
    old_hash = None
    if os.path.exists(stamp_path):
        with open(stamp_path, "r") as f:
            old_hash = f.read().strip()

    if not args.force_codegen and new_hash == old_hash and generated_present:
        print("+ codegen inputs unchanged — skipping codegen (incremental build)")
    else:
        run([rexglue, "codegen", manifest_path], check=args.strict_codegen)

        # codegen re-stamps sdk_version into the manifest it was given; blank it
        # back out in the working tree.
        with open(manifest_path, "r") as f:
            lines = f.readlines()
        with open(manifest_path, "w") as f:
            for line in lines:
                if line.startswith("sdk_version"):
                    f.write('sdk_version = ""\n')
                else:
                    f.write(line)

        os.makedirs("out", exist_ok=True)
        with open(stamp_path, "w") as f:
            f.write(new_hash)

    build_env = None
    if args.android:
        use_host_rexglue(rexglue, android_sdk_dir)
        build_env = host_sdk_env(sdk_dir)

    run(["cmake", "--preset", preset] + cmake_configure_args)
    run(["cmake", "--build", "--preset", preset, "--parallel", str(os.cpu_count() or 1)], env=build_env)

    if args.android:
        stage_android_libs(build_dir)
        return  # the APK is Gradle's (android/)

    print(f"+ cp {build_output} {exe_name}")
    shutil.copy2(build_output, exe_name)

    # The native renderer's ahead-of-time compiled shaders, and the F2
    # debugger's disassembly/HLSL sidecar, are both linked into the exe itself
    # (see src/gpu/guest_shaders.h and src/gpu/native_renderer_shader_debug.cpp).
    # Neither is a loose file to stage.

    staged_vulkan = os.path.join("out", "build", preset, VULKAN_RUNTIME_DIR)
    if os.path.isdir(staged_vulkan):
        print(f"+ cp -r {staged_vulkan} {VULKAN_RUNTIME_DIR}")
        shutil.copytree(staged_vulkan, VULKAN_RUNTIME_DIR, dirs_exist_ok=True)

    # rexglue_configure_target() POST_BUILD-copies the SDK's runtime shared
    # libs (rexruntime, TracyClient, ...) next to the exe inside the build
    # dir on every platform, so they just need to follow the exe out like
    # the shader packs above.
    lib_suffix = lib_extension()
    for name in os.listdir(build_dir):
        # GPU plugins are never loaded (src/gpu/native_renderer.h); older
        # build dirs may still hold one.
        if name.startswith(("rexgpu-", "librexgpu-")):
            continue
        if name.endswith(lib_suffix):
            src = os.path.join(build_dir, name)
            print(f"+ cp {src} {name}")
            shutil.copy2(src, name)


if __name__ == "__main__":
    main()
