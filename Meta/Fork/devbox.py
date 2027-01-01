#!/usr/bin/env python3
"""
A remote build machine for this fork, on Modal.

The laptop stays cool: sources sync to a cloud sandbox, which builds and tests there.

  devbox.py up                 Start the sandbox (from the last snapshot, if any).
  devbox.py sync               Send the working tree (tracked and untracked files) to the sandbox.
  devbox.py sh '<command>'     Run a shell command in /work/ladybird and stream its output.
  devbox.py shi '<command>'    The same in a PID namespace of its own, for commands that start a browser.
  devbox.py build [target]     sync, then build.
  devbox.py snapshot           Save the sandbox disk, so that the next 'up' starts from it.
  devbox.py get <remote> <local>   Copy a file from the sandbox.
  devbox.py put <local> <remote>   Copy a file to the sandbox.
  devbox.py down               Snapshot and stop the sandbox.
  devbox.py restart            Stop the sandbox without a snapshot (the next command starts it from the last one).
  devbox.py status

Run with a Python that has the `modal` package.
"""

import base64
import json
import os
import subprocess
import sys
import tempfile

from pathlib import Path

import modal

APP_NAME = "ladybird-mcp"
# DEVBOX_NAME selects another sandbox, so that two working trees can build at once.
SANDBOX_NAME = os.environ.get("DEVBOX_NAME", "devbox")
IMAGE_KEY = "image_id" if SANDBOX_NAME == "devbox" else f"image_id_{SANDBOX_NAME}"
SYNC_REF = f"refs/devbox/sync-{SANDBOX_NAME}"
CI_IMAGE = "ghcr.io/ladybirdbrowser/ladybird-ci:2026.12.28"
UPSTREAM = "https://github.com/LadybirdBrowser/ladybird.git"
REMOTE_ROOT = "/work/ladybird"
GVISOR_SHIM = "/usr/local/lib/gvisor_shim.so"
REPO = Path(__file__).resolve().parents[2]
STATE_FILE = Path.home() / ".cache" / "ladybird-devbox.json"

ENVIRONMENT = (
    "unset PYTHONPATH PYTHONHASHSEED; export HOME=/home/dev USER=dev CC=clang CXX=clang++ CCACHE_DIR=/work/ccache SCCACHE_DIR=/work/sccache "
    "XDG_RUNTIME_DIR=/tmp/xdg QT_QPA_PLATFORM=offscreen; mkdir -p /tmp/xdg; "
)


def load_state() -> dict:
    if STATE_FILE.exists():
        return json.loads(STATE_FILE.read_text())
    return {}


def save_state(state: dict) -> None:
    STATE_FILE.parent.mkdir(parents=True, exist_ok=True)
    STATE_FILE.write_text(json.dumps(state, indent=2))


def app() -> modal.App:
    return modal.App.lookup(APP_NAME, create_if_missing=True)


def find_sandbox():
    try:
        sandbox = modal.Sandbox.from_name(APP_NAME, SANDBOX_NAME)
    except Exception:
        return None
    if sandbox.poll() is not None:
        return None
    return sandbox


def up():
    sandbox = find_sandbox()
    if sandbox is not None:
        return sandbox

    state = load_state()
    image_id = state.get(IMAGE_KEY) or state.get("image_id")
    if image_id:
        print(f"Starting from snapshot {image_id}", file=sys.stderr)
        image = modal.Image.from_id(image_id)
    else:
        print("Starting from the upstream CI image", file=sys.stderr)
        image = modal.Image.from_registry(CI_IMAGE)

    sandbox = modal.Sandbox.create(
        "sleep",
        "infinity",
        app=app(),
        name=SANDBOX_NAME,
        image=image,
        cpu=(4, 48),
        memory=(32768, 98304),
        timeout=24 * 60 * 60,
        idle_timeout=3 * 60 * 60,
    )
    print(f"Sandbox {sandbox.object_id}", file=sys.stderr)
    # The build refuses to run as root.
    setup = sandbox.exec(
        "bash",
        "-c",
        "id dev >/dev/null 2>&1 || useradd --create-home --shell /bin/bash dev; "
        "mkdir -p /work && chown dev:dev /work && chown -R dev:dev /opt/cargo /opt/rustup",
    )
    setup.wait()
    return sandbox


def run(sandbox, command: str, check: bool = True, quiet: bool = False, isolate: bool = False) -> int:
    # A browser that exits takes the sandbox with it, unless nothing it does at exit can reach the sandbox's own
    # init: in a PID namespace of its own, the command sees (and can signal) only its own processes. The sandbox lets
    # only a user namespace make one, and that one maps the same user.
    isolation = (
        ("unshare", "--user", "--map-user=dev", "--map-group=dev", "--pid", "--fork", "--mount-proc", "--kill-child")
        if isolate
        else ()
    )
    process = sandbox.exec(
        "runuser",
        "-u",
        "dev",
        "--",
        # A session of its own: a browser that signals its process group at shutdown must not reach the sandbox's
        # own processes, which ends the sandbox.
        "setsid",
        "--wait",
        *isolation,
        "bash",
        "-c",
        f"{ENVIRONMENT} cd {REMOTE_ROOT} 2>/dev/null || cd /work; {command}",
        timeout=6 * 60 * 60,
    )
    for line in process.stdout:
        if not quiet:
            sys.stdout.write(line)
            sys.stdout.flush()
    error_output = process.stderr.read()
    if error_output and not quiet:
        sys.stderr.write(error_output)
    code = process.wait()
    if check and code != 0:
        raise SystemExit(code)
    return code


def git(*arguments: str, env: dict | None = None) -> str:
    return subprocess.run(
        ["git", "-C", str(REPO), *arguments], check=True, capture_output=True, text=True, env=env
    ).stdout.strip()


def working_tree_commit() -> str:
    """A commit object holding the working tree as it is now, without touching the index or any branch."""
    with tempfile.TemporaryDirectory() as directory:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(directory) / "index"))
        git("read-tree", "HEAD", env=env)
        git("add", "--all", env=env)
        tree = git("write-tree", env=env)
    return git("commit-tree", tree, "-p", "HEAD", "-m", "devbox sync")


def sync(sandbox) -> None:
    base = git("merge-base", "HEAD", "origin/master")
    run(
        sandbox,
        f"test -d {REMOTE_ROOT}/.git || (git clone {UPSTREAM} {REMOTE_ROOT} && cd {REMOTE_ROOT} && git checkout --detach {base}); "
        f"cd {REMOTE_ROOT} && (git cat-file -e {base} 2>/dev/null || git fetch origin)",
    )

    commit = working_tree_commit()
    with tempfile.TemporaryDirectory() as directory:
        bundle = Path(directory) / "sync.bundle"
        git("update-ref", SYNC_REF, commit)
        git("bundle", "create", str(bundle), f"{base}..{SYNC_REF}")
        data = bundle.read_bytes()

    put(sandbox, data, "/tmp/sync.bundle")

    run(
        sandbox,
        f"git fetch --quiet /tmp/sync.bundle {SYNC_REF} && git checkout --quiet --force --detach FETCH_HEAD "
        "&& git clean -fdq -e Build && git log -1 --format='synced %h'",
    )
    install_gvisor_shim(sandbox)


def install_gvisor_shim(sandbox) -> None:
    """Makes the sandbox's kernel (gVisor) behave as Linux where the browser needs it to: see gvisor_shim.c.

    The browser starts its helpers with a short list of environment variables, so LD_PRELOAD would not reach them:
    the shim is preloaded into every process of the sandbox instead.
    """
    source = f"{REMOTE_ROOT}/Meta/Fork/gvisor_shim.c"
    process = sandbox.exec(
        "bash",
        "-c",
        f"test {GVISOR_SHIM} -nt {source} && exit 0; "
        # NB: Every new process loads the file, so it is replaced in one step.
        f"clang -shared -fPIC -O2 -o {GVISOR_SHIM}.new {source} && mv {GVISOR_SHIM}.new {GVISOR_SHIM} "
        f"&& echo {GVISOR_SHIM} > /etc/ld.so.preload",
    )
    if process.wait() != 0:
        print(f"Could not install the gVisor shim: {process.stderr.read()}", file=sys.stderr)


def put(sandbox, data: bytes, remote_path: str) -> None:
    process = sandbox.exec("runuser", "-u", "dev", "--", "bash", "-c", f"base64 -d > '{remote_path}'")
    encoded = base64.b64encode(data)
    for offset in range(0, len(encoded), 1 << 20):
        process.stdin.write(encoded[offset : offset + (1 << 20)])
        process.stdin.drain()
    process.stdin.write_eof()
    process.stdin.drain()
    if process.wait() != 0:
        raise SystemExit(f"Failed to write {remote_path}: {process.stderr.read()}")


def get(sandbox, remote_path: str) -> bytes:
    process = sandbox.exec("bash", "-c", f"base64 -w0 '{remote_path}'")
    encoded = process.stdout.read()
    if process.wait() != 0:
        raise SystemExit(f"Failed to read {remote_path}: {process.stderr.read()}")
    return base64.b64decode(encoded)


def snapshot(sandbox) -> None:
    image = sandbox.snapshot_filesystem(timeout=3600)
    state = load_state()
    state[IMAGE_KEY] = image.object_id
    save_state(state)
    print(f"Snapshot {image.object_id}", file=sys.stderr)


def main() -> None:
    if len(sys.argv) < 2:
        print(__doc__)
        raise SystemExit(2)

    command, arguments = sys.argv[1], sys.argv[2:]

    if command == "status":
        sandbox = find_sandbox()
        print("running " + sandbox.object_id if sandbox else "stopped", load_state())
        return

    if command == "restart":
        # Stops the sandbox without a snapshot, so that the next command starts it again from the last one. The build
        # uses -march=native, so binaries from the snapshot can hit "Illegal instruction" on another host CPU:
        # restart until they run.
        sandbox = find_sandbox()
        if sandbox:
            sandbox.terminate()
        return

    if command == "down":
        sandbox = find_sandbox()
        if sandbox:
            snapshot(sandbox)
            sandbox.terminate()
        return

    sandbox = up()

    if command == "up":
        pass
    elif command == "sync":
        sync(sandbox)
    elif command == "sh":
        run(sandbox, " ".join(arguments))
    elif command == "shi":
        run(sandbox, " ".join(arguments), isolate=True)
    elif command == "build":
        sync(sandbox)
        target = " ".join(arguments)
        run(sandbox, f"./Meta/ladybird.py build --preset Release --jobs 48 {target}")
    elif command == "snapshot":
        snapshot(sandbox)
    elif command == "get":
        Path(arguments[1]).write_bytes(get(sandbox, arguments[0]))
    elif command == "put":
        put(sandbox, Path(arguments[0]).read_bytes(), arguments[1])
    else:
        print(__doc__)
        raise SystemExit(2)


if __name__ == "__main__":
    main()
