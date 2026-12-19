#!/usr/bin/env python3
"""Fresh-workspace regression harness for Hermes/u (host + Dolphin Wii).

Exports a committed Git revision into a brand-new workspace directory, builds
host and offline Wii targets (via the pinned devkitppc-void:baseline container
with --network none), runs Phase 0, Phase 1A (with independent cross-boot
persistence), and production entropy-policy tests against isolated Dolphin user
directories, freshly formatted FAT32 WiiSD.raw images, and a fresh ephemeral
HTTPS/SSE fixture server.

Execution scope:
  - macOS host native builds and runs
  - Dolphin emulation Wii runs (NOT physical Wii hardware)
  - Loopback TLS fixture server (NOT live OpenRouter inference)

No source repository files, pre-existing Dolphin directories, or real Dolphin
profiles are read for test state or mutated.
"""

import argparse
import datetime
import hashlib
import io
import json
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid

PINNED_IMAGE = "devkitppc-void:baseline"
PINNED_INDEX_DIGEST = "sha256:535c7a4402ac22978a136e12e6d38d751a8a6abe4dafacf73478db7a0ebcdd32"
PINNED_MANIFEST_DIGEST = "sha256:16e8a4c1410b066224033664317c1363c0ab23f26a2d5835929c319501477a05"
REBUILD_KIT_IMAGE = "devkitppc-void:rebuild-kit"
REBUILD_KIT_INDEX_DIGEST = "sha256:5003625546963db3f91abae5d815cd31717b7192d98d11ef17f1d77214771d8c"
REBUILD_KIT_MANIFEST_DIGEST = "sha256:e834e88ae15a55e609704d4e4c67193db34c64b10b7ddf19509419ee1e3ad528"
HOST_PROVENANCE_DIR = os.path.expanduser("~/.hermes/artifacts/devkitppc-void-20261213")

MBEDTLS_VER = "3.6.8"
MBEDTLS_URL = f"https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-{MBEDTLS_VER}/mbedtls-{MBEDTLS_VER}.tar.bz2"
MBEDTLS_SHA256 = "bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b"

DOLPHIN_BIN = "/Applications/Dolphin.app/Contents/MacOS/Dolphin"

CORE_SRCS = [
    "src/hm_json.c",
    "src/hm_sse.c",
    "src/hm_approval.c",
    "src/hm_acct.c",
    "src/hm_store.c",
    "src/hm_delegate.c",
    "src/hm_live.c",
    "src/hm_seed.c",
    "src/hm_runtime.c",
]
P1A_SRCS = ["src/hm_http_tls.c", "src/hm_store_file.c", "tests/phase1a_suite.c"]
P0_TEST_SRCS = ["tests/test_suite.c", "tests/test_seed_suite.c", "tests/test_live_suite.c"]
HOST_CFLAGS = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Iinclude", "-Itests"]
WII_CFLAGS = [
    "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
    "-DGEKKO", "-mrvl", "-mcpu=750", "-meabi", "-mhard-float",
]
MBEDTLS_DEFS = ['-DMBEDTLS_CONFIG_FILE="hm_mbedtls_config.h"']

BOOT_MARKER = "Starting core = Wii mode"
SHUTDOWN_MARKER = "IOCTL_STM_IDLE or IOCTL_STM_SHUTDOWN received"

# Ensure local helper imports work when executed directly.
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import mkfat32  # noqa: E402
import read_fat32_file  # noqa: E402


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_tree(root, subdirs=("include", "library")):
    """Deterministic SHA-256 over sorted relative paths and contents."""
    h = hashlib.sha256()
    count = 0
    for sub in subdirs:
        base = os.path.join(root, sub)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames.sort()
            for name in sorted(filenames):
                full = os.path.join(dirpath, name)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                h.update(rel.encode("utf-8"))
                h.update(b"\0")
                h.update(sha256_file(full).encode("ascii"))
                h.update(b"\n")
                count += 1
    return h.hexdigest(), count


def check_port_free(host, port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind((host, port))
        except OSError as exc:
            raise RuntimeError(f"port {host}:{port} already in use: {exc}") from exc


def parse_kv_line(text):
    """Parse KEY=VALUE pairs from the first line containing PASS=."""
    for line in text.splitlines():
        if "PASS=" in line:
            kv = {}
            for m in re.finditer(r"([A-Z_]+)=([^\s]+)", line):
                kv[m.group(1)] = m.group(2)
            return line.strip(), kv
    return "", {}


def parse_mbedtls_version(mbedtls_root):
    info_h = os.path.join(mbedtls_root, "include", "mbedtls", "build_info.h")
    if not os.path.isfile(info_h):
        return None
    with open(info_h, "r", encoding="utf-8", errors="replace") as f:
        m = re.search(r'#define\s+MBEDTLS_VERSION_STRING\s+"([^"]+)"', f.read())
    return m.group(1) if m else None


class Harness:
    def __init__(self, args):
        self.args = args
        self.repo_root = os.path.abspath(args.repo)
        self.run_id = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:6]
        if args.out_dir:
            self.out_dir = os.path.abspath(args.out_dir)
            os.makedirs(self.out_dir, exist_ok=False)
        else:
            self.out_dir = tempfile.mkdtemp(prefix=f"hm-regression-{self.run_id}-")
        self.ws = os.path.join(self.out_dir, "workspace")
        self.log_dir = os.path.join(self.out_dir, "logs")
        self.cert_dir = os.path.join(self.out_dir, "certs")
        self.artifact_dir = os.path.join(self.out_dir, "extracted")
        os.makedirs(self.ws, exist_ok=True)
        os.makedirs(self.log_dir, exist_ok=True)
        os.makedirs(self.cert_dir, exist_ok=True)
        os.makedirs(self.artifact_dir, exist_ok=True)

        self.step_idx = 0
        self.commands = []
        self.artifacts = {}
        self.suites = {}
        self.checks = []
        self.blockers = []
        self.server_proc = None
        self.server_log_fh = None
        self.report: dict[str, object] = {
            "schema_version": 1,
            "run_id": self.run_id,
            "started_utc": utc_now(),
            "finished_utc": None,
            "execution_scope": {
                "host_native": True,
                "dolphin_emulation": True,
                "physical_hardware": False,
                "live_inference": False,
                "note": "Dolphin HLEs IOS58/network stack over host loopback; results are emulator results, not physical Wii hardware.",
            },
            "out_dir": self.out_dir,
            "workspace_dir": self.ws,
            "git": {},
            "toolchain": {},
            "provenance": {},
            "mbedtls": {},
            "fixture_server": {},
            "artifacts": self.artifacts,
            "suites": self.suites,
            "parity_comparisons": [],
            "commands": self.commands,
            "blockers": self.blockers,
            "overall_pass": False,
        }

    def run_cmd(self, label, argv, cwd=None, timeout=300, check=True, env=None):
        self.step_idx += 1
        log_path = os.path.join(self.log_dir, f"{self.step_idx:02d}-{label}.log")
        started = utc_now()
        t0 = time.monotonic()
        proc = subprocess.run(
            argv,
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
        )
        wall_s = round(time.monotonic() - t0, 3)
        with open(log_path, "w", encoding="utf-8") as f:
            f.write(proc.stdout)
        rec = {
            "step": self.step_idx,
            "label": label,
            "argv": argv,
            "cmd_display": " ".join(shlex.quote(x) for x in argv),
            "cwd": cwd or os.getcwd(),
            "started_utc": started,
            "wall_s": wall_s,
            "exit_code": proc.returncode,
            "log_path": log_path,
        }
        self.commands.append(rec)
        if check and proc.returncode != 0:
            tail = "\n".join(proc.stdout.splitlines()[-25:])
            raise RuntimeError(f"step {label} failed (exit {proc.returncode}):\n{tail}")
        return proc, rec

    def run_container(self, label, image, bash_script, mount_dir=None, timeout=600, check=True):
        """Run an offline Apple container without --rm (safe for unattended scanners)."""
        cname = f"hm-reg-{self.run_id.lower()}-{self.step_idx + 1}-{label}".replace("_", "-")
        argv = ["container", "run", "--network", "none", "--name", cname]
        if mount_dir:
            argv += ["-v", f"{mount_dir}:/work", "-w", "/work"]
        argv += [image, "bash", "-lc", bash_script]
        try:
            return self.run_cmd(label, argv, timeout=timeout, check=check)
        finally:
            subprocess.run(
                ["container", "delete", cname],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            )

    def record_artifact(self, key, path, extra=None):
        st = os.stat(path)
        rec = {
            "path": path,
            "bytes": st.st_size,
            "sha256": sha256_file(path),
        }
        if extra:
            rec.update(extra)
        self.artifacts[key] = rec
        return rec

    def collect_git_info(self):
        rev = self.run_cmd("git-rev-parse", ["git", "-C", self.repo_root, "rev-parse", self.args.git_ref])[0].stdout.strip()
        head = self.run_cmd("git-head", ["git", "-C", self.repo_root, "rev-parse", "HEAD"])[0].stdout.strip()
        branch = self.run_cmd("git-branch", ["git", "-C", self.repo_root, "branch", "--show-current"])[0].stdout.strip()
        status = self.run_cmd("git-status", ["git", "-C", self.repo_root, "status", "--short"])[0].stdout.strip()
        self.git_info = {
            "repo_root": self.repo_root,
            "requested_ref": self.args.git_ref,
            "archived_commit": rev,
            "checkout_head": head,
            "checkout_branch": branch or "(detached)",
            "working_tree_dirty": bool(status),
            "working_tree_status": status.splitlines() if status else [],
        }
        self.report["git"] = self.git_info

    def export_fresh_workspace(self):
        rev = self.git_info["archived_commit"]
        proc = subprocess.run(
            ["git", "-C", self.repo_root, "archive", "--format=tar", rev],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        )
        with tarfile.open(fileobj=io.BytesIO(proc.stdout), mode="r:") as tf:
            for member in tf.getmembers():
                parts = member.name.split("/")
                if member.name.startswith("/") or ".." in parts or not (member.isfile() or member.isdir()):
                    raise RuntimeError(f"unsafe git archive member: {member.name}")
            tf.extractall(self.ws)
        for name in ("run_regression.py", "mkfat32.py", "read_fat32_file.py"):
            local = os.path.join(SCRIPT_DIR, name)
            archived = os.path.join(self.ws, "tests", name)
            if sha256_file(local) != sha256_file(archived):
                raise RuntimeError(f"executing {name} differs from archived commit; commit changes first")
        os.makedirs(os.path.join(self.ws, "build", "certs"), exist_ok=True)
        os.makedirs(os.path.join(self.ws, "build", "mbedtls_host"), exist_ok=True)
        os.makedirs(os.path.join(self.ws, "build", "mbedtls_wii"), exist_ok=True)

    def verify_toolchain_and_provenance(self):
        # Host tool versions
        cc_ver = self.run_cmd("host-cc-ver", ["cc", "--version"])[0].stdout.splitlines()[0]
        py_ver = sys.version.splitlines()[0]
        ossl_ver = self.run_cmd("host-openssl-ver", ["openssl", "version"])[0].stdout.strip()
        dolphin_ver = self.run_cmd("dolphin-ver", [self.args.dolphin, "--version"])[0].stdout.strip()
        ccli_ver = self.run_cmd("container-ver", ["container", "--version"])[0].stdout.strip()

        # Inspect pinned build image
        insp = self.run_cmd("inspect-build-image", ["container", "image", "inspect", self.args.image])[0].stdout
        img_data = json.loads(insp)[0]
        idx_digest = img_data["configuration"]["descriptor"]["digest"]
        man_digest = img_data["variants"][0]["digest"]
        if not self.args.allow_image_override and (idx_digest != PINNED_INDEX_DIGEST or man_digest != PINNED_MANIFEST_DIGEST):
            raise RuntimeError(f"pinned image digest mismatch: index={idx_digest} manifest={man_digest}")

        # In-container toolchain identity
        tc_proc, _ = self.run_container(
            "toolchain-identity",
            self.args.image,
            (
                "powerpc-eabi-gcc --version | head -n 1; "
                "powerpc-eabi-ld --version | head -n 1; "
                "command -v elf2dol bin2s gcdsptool; "
                "sha256sum /opt/devkitpro/libogc/lib/wii/libogc.a "
                "/opt/devkitpro/libogc/lib/wii/libfat.a; "
                "grep '^PRETTY_NAME=' /etc/os-release; uname -m"
            ),
        )
        tc_lines = tc_proc.stdout.strip().splitlines()

        self.toolchain_info = {
            "host_cc": cc_ver,
            "host_python": py_ver,
            "host_openssl": ossl_ver,
            "dolphin_bin": self.args.dolphin,
            "dolphin_version": dolphin_ver,
            "container_cli": ccli_ver,
            "wii_image": self.args.image,
            "wii_image_index_digest": idx_digest,
            "wii_image_manifest_digest": man_digest,
            "wii_image_pin_verified": (
                idx_digest == PINNED_INDEX_DIGEST and man_digest == PINNED_MANIFEST_DIGEST
            ),
            "container_details": tc_lines,
        }
        self.report["toolchain"] = self.toolchain_info

        # Provenance checks: host dir + rebuild-kit OCI image
        host_prov_present = os.path.isdir(HOST_PROVENANCE_DIR)
        prov = {
            "host_provenance_dir": HOST_PROVENANCE_DIR,
            "host_provenance_present": host_prov_present,
            "rebuild_kit_image": REBUILD_KIT_IMAGE,
            "rebuild_kit_present": False,
            "rebuild_kit_index_digest": None,
            "rebuild_kit_manifest_digest": None,
            "rebuild_kit_files_verified": False,
            "rebuild_kit_file_count": None,
        }
        if not host_prov_present:
            self.blockers.append(
                f"Host provenance directory {HOST_PROVENANCE_DIR} is absent; "
                f"checking OCI rebuild kit {REBUILD_KIT_IMAGE} instead."
            )

        rk_insp, _ = self.run_cmd(
            "inspect-rebuild-kit",
            ["container", "image", "inspect", REBUILD_KIT_IMAGE],
            check=False,
        )
        if rk_insp.returncode == 0:
            rk_data = json.loads(rk_insp.stdout)[0]
            prov["rebuild_kit_present"] = True
            prov["rebuild_kit_index_digest"] = rk_data["configuration"]["descriptor"]["digest"]
            prov["rebuild_kit_manifest_digest"] = rk_data["variants"][0]["digest"]
            if (prov["rebuild_kit_index_digest"] != REBUILD_KIT_INDEX_DIGEST or
                    prov["rebuild_kit_manifest_digest"] != REBUILD_KIT_MANIFEST_DIGEST):
                raise RuntimeError("rebuild-kit image digest mismatch")
            if self.args.verify_rebuild_kit:
                rk_chk, _ = self.run_container(
                    "verify-rebuild-kit",
                    REBUILD_KIT_IMAGE,
                    "cd /opt/rebuild-kit && sha256sum -c --quiet files.sha256 && wc -l < files.sha256",
                    timeout=180,
                    check=False,
                )
                if rk_chk.returncode == 0:
                    prov["rebuild_kit_files_verified"] = True
                    prov["rebuild_kit_file_count"] = int(rk_chk.stdout.strip().splitlines()[-1])
                else:
                    raise RuntimeError("rebuild-kit files.sha256 verification failed")
        else:
            msg = f"OCI rebuild-kit image {REBUILD_KIT_IMAGE} not found locally"
            if self.args.verify_rebuild_kit:
                raise RuntimeError(msg)
            self.blockers.append(msg)

        self.prov_info = prov
        self.report["provenance"] = prov

    def prepare_mbedtls(self):
        dst = os.path.join(self.ws, "third_party", "mbedtls")
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        source_mode = None
        source_ref = None
        tarball_sha = None

        if self.args.mbedtls_tarball:
            tb = os.path.abspath(self.args.mbedtls_tarball)
            tarball_sha = sha256_file(tb)
            if tarball_sha != MBEDTLS_SHA256:
                raise RuntimeError(f"Mbed TLS tarball SHA-256 mismatch: {tarball_sha} != {MBEDTLS_SHA256}")
            self.run_cmd(
                "extract-mbedtls-tarball",
                [
                    "tar", "-xjf", tb, "-C", os.path.dirname(dst),
                    f"mbedtls-{MBEDTLS_VER}/include", f"mbedtls-{MBEDTLS_VER}/library",
                ],
            )
            os.rename(os.path.join(os.path.dirname(dst), f"mbedtls-{MBEDTLS_VER}"), dst)
            source_mode = "local_tarball_sha256_verified"
            source_ref = tb
        elif self.args.mbedtls_dir:
            src = os.path.abspath(self.args.mbedtls_dir)
            if not os.path.isdir(os.path.join(src, "library")) or not os.path.isdir(os.path.join(src, "include")):
                raise RuntimeError(f"--mbedtls-dir missing include/ or library/: {src}")
            shutil.copytree(os.path.join(src, "include"), os.path.join(dst, "include"))
            shutil.copytree(os.path.join(src, "library"), os.path.join(dst, "library"))
            source_mode = "local_dir_no_archive_sha256"
            source_ref = src
            self.blockers.append(
                f"Mbed TLS {MBEDTLS_VER} was copied from an existing local directory ({src}); "
                "cached upstream tarball (mbedtls-3.6.8.tar.bz2) is absent for offline archive-hash verification."
            )
        elif self.args.fetch_mbedtls:
            tb = os.path.join(self.ws, "build", f"mbedtls-{MBEDTLS_VER}.tar.bz2")
            self.run_cmd("fetch-mbedtls", ["curl", "-fsSL", "-o", tb, MBEDTLS_URL], timeout=180)
            tarball_sha = sha256_file(tb)
            if tarball_sha != MBEDTLS_SHA256:
                raise RuntimeError(f"fetched Mbed TLS SHA-256 mismatch: {tarball_sha} != {MBEDTLS_SHA256}")
            self.run_cmd(
                "extract-mbedtls-fetched",
                [
                    "tar", "-xjf", tb, "-C", os.path.dirname(dst),
                    f"mbedtls-{MBEDTLS_VER}/include", f"mbedtls-{MBEDTLS_VER}/library",
                ],
            )
            os.rename(os.path.join(os.path.dirname(dst), f"mbedtls-{MBEDTLS_VER}"), dst)
            source_mode = "fetched_upstream_sha256_verified"
            source_ref = MBEDTLS_URL
        else:
            raise RuntimeError(
                "No Mbed TLS source specified. Pass --mbedtls-dir, --mbedtls-tarball, or --fetch-mbedtls."
            )

        ver = parse_mbedtls_version(dst)
        if ver != MBEDTLS_VER:
            raise RuntimeError(f"unexpected Mbed TLS version: {ver} (expected {MBEDTLS_VER})")
        tree_sha, file_count = sha256_tree(dst)
        self.mbedtls_info = {
            "version": ver,
            "source_mode": source_mode,
            "source_ref": source_ref,
            "expected_tarball_sha256": MBEDTLS_SHA256,
            "verified_tarball_sha256": tarball_sha,
            "tree_sha256": tree_sha,
            "tree_file_count": file_count,
        }
        self.report["mbedtls"] = self.mbedtls_info

    def generate_certs_and_start_server(self):
        check_port_free("127.0.0.1", 18443)
        check_port_free("127.0.0.1", 18444)

        srv_script = os.path.join(self.ws, "tests", "local_https_server.py")
        self.run_cmd(
            "gen-fixture-certs",
            [sys.executable, srv_script, "--gen-only", "--cert-dir", self.cert_dir],
            cwd=self.ws,
        )
        # Copy generated test_ca_pem.h into fresh workspace build/certs/
        shutil.copy2(
            os.path.join(self.cert_dir, "test_ca_pem.h"),
            os.path.join(self.ws, "build", "certs", "test_ca_pem.h"),
        )
        self.record_artifact("fixture_ca_crt", os.path.join(self.cert_dir, "ca.crt"))
        self.record_artifact("fixture_ca_header", os.path.join(self.cert_dir, "test_ca_pem.h"))

        ready_file = os.path.join(self.out_dir, "fixture_server_ready.json")
        srv_log_path = os.path.join(self.log_dir, "fixture-server.log")
        self.server_log_fh = open(srv_log_path, "w", encoding="utf-8")
        server_argv = [
            sys.executable, srv_script,
            "--reuse-certs", "--cert-dir", self.cert_dir,
            "--valid-port", "18443", "--bad-port", "18444",
            "--ready-file", ready_file,
        ]
        self.server_proc = subprocess.Popen(
            server_argv,
            cwd=self.ws,
            stdout=self.server_log_fh,
            stderr=subprocess.STDOUT,
            text=True,
        )
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self.server_proc.poll() is not None:
                raise RuntimeError(f"fixture server exited prematurely (rc={self.server_proc.returncode})")
            if os.path.isfile(ready_file):
                break
            time.sleep(0.05)
        else:
            raise RuntimeError("timed out waiting for fixture server ready file")

        self.report["fixture_server"] = {
            "pid": self.server_proc.pid,
            "argv": server_argv,
            "cwd": self.ws,
            "host": "127.0.0.1",
            "valid_port": 18443,
            "bad_port": 18444,
            "cert_dir": self.cert_dir,
            "log_path": srv_log_path,
            "ready_file": ready_file,
        }

    def stop_server(self):
        if self.server_proc is not None and self.server_proc.poll() is None:
            self.server_proc.terminate()
            try:
                self.server_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.server_proc.kill()
                self.server_proc.wait(timeout=5)
        if self.server_log_fh is not None:
            self.server_log_fh.close()
            self.server_log_fh = None

    def make_dolphin_user(self, name, seed_sd_from=None):
        user_dir = os.path.join(self.out_dir, f"dolphin-{name}")
        load_dir = os.path.join(user_dir, "Load")
        os.makedirs(load_dir, exist_ok=True)
        sd_path = os.path.join(load_dir, "WiiSD.raw")
        if seed_sd_from:
            shutil.copy2(seed_sd_from, sd_path)
        else:
            mkfat32.write_fat32_image(sd_path, size_mib=self.args.sd_size_mib, volume_label="WIISD")
        return user_dir, sd_path

    def run_dolphin(self, label, dol_path, user_dir, pin_rtc_epoch=None, timeout=180):
        argv = [
            self.args.dolphin, "--batch", "--user", user_dir,
            "-C", "Dolphin.Core.GFXBackend=Null",
            "-C", "Dolphin.DSP.Backend=NoAudio",
            "-C", "Dolphin.Core.WiiSDCard=True",
        ]
        if pin_rtc_epoch is not None:
            argv += [
                "-C", "Dolphin.Core.EnableCustomRTC=True",
                "-C", f"Dolphin.Core.CustomRTCValue={pin_rtc_epoch}",
            ]
        argv += [
            "-C", "Logger.Options.WriteToFile=True",
            "-C", "Logger.Options.Verbosity=4",
            "-C", "Logger.Logs.BOOT=True",
            "-C", "Logger.Logs.IOS_STM=True",
            "-e", dol_path,
        ]
        proc, rec = self.run_cmd(label, argv, cwd=self.ws, timeout=timeout, check=False)
        log_file = os.path.join(user_dir, "Logs", "dolphin.log")
        boot_line = ""
        shutdown_line = ""
        if os.path.isfile(log_file):
            with open(log_file, "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    if BOOT_MARKER in line and not boot_line:
                        boot_line = line.strip()
                    if SHUTDOWN_MARKER in line and not shutdown_line:
                        shutdown_line = line.strip()
        liveness_ok = bool(boot_line) and bool(shutdown_line)
        return {
            "exit_code": proc.returncode,
            "wall_s": rec["wall_s"],
            "dolphin_log": log_file,
            "boot_line": boot_line,
            "shutdown_line": shutdown_line,
            "liveness_ok": liveness_ok,
            "rtc_epoch": pin_rtc_epoch,
        }

    def extract_sd_file(self, sd_path, filename, save_as):
        data = read_fat32_file.read_fat32_file(sd_path, filename)
        out_path = os.path.join(self.artifact_dir, save_as)
        with open(out_path, "wb") as f:
            f.write(data)
        self.record_artifact(f"sd_{save_as}", out_path)
        return data.decode("utf-8", errors="replace").strip(), out_path

    def build_host_all(self):
        # Phase 0 host
        self.run_cmd(
            "build-host-p0",
            ["cc"] + HOST_CFLAGS + ["-o", "build/hm_test_host"] + CORE_SRCS + P0_TEST_SRCS + ["tests/main_host.c"],
            cwd=self.ws,
        )
        self.record_artifact("hm_test_host", os.path.join(self.ws, "build", "hm_test_host"))

        # Mbed TLS host static library
        build_tls_sh = (
            'set -euo pipefail; '
            'for f in third_party/mbedtls/library/*.c; do '
            '  cc -std=c11 -O2 -Iinclude -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library '
            '    -DMBEDTLS_CONFIG_FILE=\\"hm_mbedtls_config.h\\" '
            '    -c "$f" -o "build/mbedtls_host/$(basename "$f" .c).o"; '
            'done; '
            'ar rcs build/libmbedtls_host.a build/mbedtls_host/*.o'
        )
        self.run_cmd("build-mbedtls-host", ["bash", "-lc", build_tls_sh], cwd=self.ws, timeout=300)
        self.record_artifact("libmbedtls_host.a", os.path.join(self.ws, "build", "libmbedtls_host.a"))

        mb_inc = ["-Iinclude", "-Ithird_party/mbedtls/include", "-Ithird_party/mbedtls/library", "-Ibuild/certs"] + MBEDTLS_DEFS
        # Phase 1A host (uses arc4random_buf(), no unsafe entropy bypass)
        self.run_cmd(
            "build-host-p1a",
            ["cc"] + HOST_CFLAGS + mb_inc + ["-o", "build/hm_p1a_host"]
            + CORE_SRCS + P1A_SRCS + ["tests/main_p1a_host.c", "build/libmbedtls_host.a"],
            cwd=self.ws,
        )
        self.record_artifact(
            "hm_p1a_host",
            os.path.join(self.ws, "build", "hm_p1a_host"),
            {"entropy_policy": "host_kernel_csprng_arc4random_buf"},
        )

        # Entropy gate host (production policy, no unsafe bypass)
        self.run_cmd(
            "build-host-entropy",
            ["cc"] + HOST_CFLAGS + mb_inc + ["-o", "build/hm_entropy_host"]
            + CORE_SRCS + P1A_SRCS + ["tests/main_entropy_host.c", "build/libmbedtls_host.a"],
            cwd=self.ws,
        )
        self.record_artifact(
            "hm_entropy_host",
            os.path.join(self.ws, "build", "hm_entropy_host"),
            {"entropy_policy": "production_fail_closed"},
        )

    def build_wii_all(self):
        # Single offline container invocation builds all Wii artifacts cleanly inside fresh workspace.
        wii_script = f"""
set -euo pipefail
export PATH=/opt/devkitpro/devkitPPC/bin:$PATH
WII_CFLAGS="-std=c11 -O2 -Wall -Wextra -Werror -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float"
MB_INC="-Iinclude -Itests -Ibuild/certs -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library -I/opt/devkitpro/libogc/include -DMBEDTLS_CONFIG_FILE=\\"hm_mbedtls_config.h\\""
LIBOGC="-L/opt/devkitpro/libogc/lib/wii -lfat -logc -lm"

# 1. Phase 0
powerpc-eabi-gcc $WII_CFLAGS -Iinclude -Itests -I/opt/devkitpro/libogc/include \
  -o build/hm_test_wii.elf {" ".join(CORE_SRCS + P0_TEST_SRCS)} tests/main_wii.c $LIBOGC
elf2dol build/hm_test_wii.elf build/hm_test_wii.dol
echo "=== SIZE hm_test_wii.elf ==="
powerpc-eabi-size build/hm_test_wii.elf

# 2. Mbed TLS 3.6.8 static library for Wii Broadway
for f in third_party/mbedtls/library/*.c; do
  powerpc-eabi-gcc -std=c11 -O2 -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float \
    -Iinclude -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library \
    -DMBEDTLS_CONFIG_FILE=\\"hm_mbedtls_config.h\\" \
    -c "$f" -o "build/mbedtls_wii/$(basename "$f" .c).o"
done
powerpc-eabi-ar rcs build/libmbedtls_wii.a build/mbedtls_wii/*.o

# 3. Phase 1A PRODUCTION build (fail-closed entropy, NO HM_ALLOW_UNSAFE_TEST_ENTROPY)
powerpc-eabi-gcc $WII_CFLAGS $MB_INC \
  -o build/hm_p1a_wii_prod.elf {" ".join(CORE_SRCS + P1A_SRCS)} tests/main_p1a_wii.c \
  build/libmbedtls_wii.a $LIBOGC
elf2dol build/hm_p1a_wii_prod.elf build/hm_p1a_wii_prod.dol
echo "=== SIZE hm_p1a_wii_prod.elf ==="
powerpc-eabi-size build/hm_p1a_wii_prod.elf

# 4. Phase 1A TEST-ONLY loopback build (-DHM_ALLOW_UNSAFE_TEST_ENTROPY)
powerpc-eabi-gcc $WII_CFLAGS -DHM_ALLOW_UNSAFE_TEST_ENTROPY $MB_INC \
  -o build/hm_p1a_wii_test.elf {" ".join(CORE_SRCS + P1A_SRCS)} tests/main_p1a_wii.c \
  build/libmbedtls_wii.a $LIBOGC
elf2dol build/hm_p1a_wii_test.elf build/hm_p1a_wii_test.dol
echo "=== SIZE hm_p1a_wii_test.elf ==="
powerpc-eabi-size build/hm_p1a_wii_test.elf

# 5. Entropy gate PRODUCTION build (NO HM_ALLOW_UNSAFE_TEST_ENTROPY)
powerpc-eabi-gcc $WII_CFLAGS $MB_INC \
  -o build/hm_entropy_wii.elf {" ".join(CORE_SRCS + P1A_SRCS)} tests/main_entropy_wii.c \
  build/libmbedtls_wii.a $LIBOGC
elf2dol build/hm_entropy_wii.elf build/hm_entropy_wii.dol
echo "=== SIZE hm_entropy_wii.elf ==="
powerpc-eabi-size build/hm_entropy_wii.elf
"""
        self.run_container("build-wii-all", self.args.image, wii_script, mount_dir=self.ws, timeout=600)

        self.record_artifact("hm_test_wii.dol", os.path.join(self.ws, "build", "hm_test_wii.dol"), {"entropy_policy": "offline_no_tls"})
        self.record_artifact("libmbedtls_wii.a", os.path.join(self.ws, "build", "libmbedtls_wii.a"))
        self.record_artifact(
            "hm_p1a_wii_prod.dol",
            os.path.join(self.ws, "build", "hm_p1a_wii_prod.dol"),
            {"entropy_policy": "production_fail_closed", "compile_only_check": True},
        )
        self.record_artifact(
            "hm_p1a_wii_test.dol",
            os.path.join(self.ws, "build", "hm_p1a_wii_test.dol"),
            {"entropy_policy": "test_only_unsafe_entropy_bypass", "flags": ["-DHM_ALLOW_UNSAFE_TEST_ENTROPY"]},
        )
        self.record_artifact(
            "hm_entropy_wii.dol",
            os.path.join(self.ws, "build", "hm_entropy_wii.dol"),
            {"entropy_policy": "production_fail_closed"},
        )

    def run_all_suites(self):
        # 1. Host Phase 0
        p0h_proc, p0h_rec = self.run_cmd("run-host-p0", [os.path.join(self.ws, "build", "hm_test_host")], cwd=self.ws)
        line, kv = parse_kv_line(p0h_proc.stdout)
        self.suites["phase0_host"] = {
            "platform": "host",
            "entropy_policy": "offline_no_tls",
            "raw_line": line,
            "metrics": kv,
            "exit_code": p0h_proc.returncode,
            "wall_s": p0h_rec["wall_s"],
            "pass": (p0h_proc.returncode == 0 and kv.get("FAIL") == "0" and int(kv.get("PASS", "0")) > 0),
        }

        # 2. Wii Phase 0 (Dolphin, fresh SD)
        p0_user, p0_sd = self.make_dolphin_user("p0")
        p0_run = self.run_dolphin("run-wii-p0", os.path.join(self.ws, "build", "hm_test_wii.dol"), p0_user)
        p0_txt, p0_txt_path = self.extract_sd_file(p0_sd, "hm_phase0_result.txt", "hm_phase0_result.txt")
        line, kv = parse_kv_line(p0_txt)
        self.record_artifact("p0_WiiSD.raw", p0_sd)
        self.suites["phase0_wii"] = {
            "platform": "dolphin",
            "entropy_policy": "offline_no_tls",
            "raw_line": line,
            "metrics": kv,
            "extracted_file": p0_txt_path,
            "dolphin": p0_run,
            "pass": (
                p0_run["exit_code"] == 0
                and p0_run["liveness_ok"]
                and kv.get("FAIL") == "0"
                and int(kv.get("PASS", "0")) > 0
            ),
        }

        # 3. Host Phase 1A Run 1 + Run 2 (separate processes, shared isolated store dir)
        p1a_host_store = os.path.join(self.out_dir, "p1a-host-store")
        os.makedirs(p1a_host_store, exist_ok=True)
        for mode in (1, 2):
            pr, rec = self.run_cmd(
                f"run-host-p1a-r{mode}",
                [os.path.join(self.ws, "build", "hm_p1a_host"), str(mode), p1a_host_store],
                cwd=self.ws,
                check=False,
            )
            line, kv = parse_kv_line(pr.stdout)
            self.suites[f"phase1a_r{mode}_host"] = {
                "platform": "host",
                "entropy_policy": "host_kernel_csprng_arc4random_buf",
                "raw_line": line,
                "metrics": kv,
                "exit_code": pr.returncode,
                "wall_s": rec["wall_s"],
                "pass": (pr.returncode == 0 and kv.get("FAIL") == "0" and int(kv.get("PASS", "0")) > 0),
            }

        # 4. Wii Phase 1A Boot 1 & Boot 2 (TEST-ONLY entropy bypass binary; separate Dolphin user dirs,
        #    ONLY WiiSD.raw carried across Boot 1 -> Boot 2 to verify true cross-boot SD persistence!)
        rtc_epoch = int(time.time())
        p1a_b1_user, p1a_b1_sd = self.make_dolphin_user("p1a-boot1")
        p1a_b1_run = self.run_dolphin(
            "run-wii-p1a-boot1",
            os.path.join(self.ws, "build", "hm_p1a_wii_test.dol"),
            p1a_b1_user,
            pin_rtc_epoch=rtc_epoch,
        )
        r1_txt, r1_txt_path = self.extract_sd_file(p1a_b1_sd, "hm_p1a_r1.txt", "hm_p1a_r1.txt")
        self.record_artifact("p1a_boot1_WiiSD.raw", p1a_b1_sd)
        line, kv = parse_kv_line(r1_txt)
        self.suites["phase1a_r1_wii"] = {
            "platform": "dolphin",
            "entropy_policy": "test_only_unsafe_entropy_bypass",
            "raw_line": line,
            "metrics": kv,
            "extracted_file": r1_txt_path,
            "dolphin": p1a_b1_run,
            "pass": (
                p1a_b1_run["exit_code"] == 0
                and p1a_b1_run["liveness_ok"]
                and kv.get("FAIL") == "0"
                and kv.get("RUN") == "1"
                and int(kv.get("PASS", "0")) > 0
            ),
        }

        # Snapshot Boot-1 SD into a brand-new Dolphin user directory for Boot 2
        p1a_b2_user, p1a_b2_sd = self.make_dolphin_user("p1a-boot2", seed_sd_from=p1a_b1_sd)
        p1a_b2_run = self.run_dolphin(
            "run-wii-p1a-boot2",
            os.path.join(self.ws, "build", "hm_p1a_wii_test.dol"),
            p1a_b2_user,
            pin_rtc_epoch=rtc_epoch,
        )
        r2_txt, r2_txt_path = self.extract_sd_file(p1a_b2_sd, "hm_p1a_r2.txt", "hm_p1a_r2.txt")
        self.record_artifact("p1a_boot2_WiiSD.raw", p1a_b2_sd)
        line, kv = parse_kv_line(r2_txt)
        self.suites["phase1a_r2_wii"] = {
            "platform": "dolphin",
            "entropy_policy": "test_only_unsafe_entropy_bypass",
            "raw_line": line,
            "metrics": kv,
            "extracted_file": r2_txt_path,
            "dolphin": p1a_b2_run,
            "pass": (
                p1a_b2_run["exit_code"] == 0
                and p1a_b2_run["liveness_ok"]
                and kv.get("FAIL") == "0"
                and kv.get("RUN") == "2"
                and int(kv.get("PASS", "0")) > 0
            ),
        }

        # 5. Host Entropy Gate (PRODUCTION policy, no unsafe bypass)
        ent_host_dir = os.path.join(self.out_dir, "entropy-host-store")
        os.makedirs(ent_host_dir, exist_ok=True)
        eh_proc, eh_rec = self.run_cmd(
            "run-host-entropy",
            [os.path.join(self.ws, "build", "hm_entropy_host"), ent_host_dir],
            cwd=self.ws,
            check=False,
        )
        for m in (3, 4):
            found_line = ""
            kv = {}
            for ln in eh_proc.stdout.splitlines():
                if f"MODE={m} " in ln:
                    found_line, kv = parse_kv_line(ln)
                    break
            self.suites[f"entropy_m{m}_host"] = {
                "platform": "host",
                "entropy_policy": "production_fail_closed",
                "raw_line": found_line,
                "metrics": kv,
                "exit_code": eh_proc.returncode,
                "wall_s": eh_rec["wall_s"],
                "pass": (eh_proc.returncode == 0 and kv.get("FAIL") == "0" and int(kv.get("PASS", "0")) > 0),
            }

        # 6. Wii Entropy Gate (PRODUCTION policy, NO HM_ALLOW_UNSAFE_TEST_ENTROPY, fresh SD)
        ent_user, ent_sd = self.make_dolphin_user("entropy")
        ent_run = self.run_dolphin(
            "run-wii-entropy",
            os.path.join(self.ws, "build", "hm_entropy_wii.dol"),
            ent_user,
            pin_rtc_epoch=rtc_epoch,
        )
        self.record_artifact("entropy_WiiSD.raw", ent_sd)
        ent_exit_txt, _ = self.extract_sd_file(ent_sd, "hm_entropy_result.txt", "hm_entropy_result.txt")
        for m in (3, 4):
            m_txt, m_path = self.extract_sd_file(ent_sd, f"hm_entropy_m{m}.txt", f"hm_entropy_m{m}.txt")
            line, kv = parse_kv_line(m_txt)
            self.suites[f"entropy_m{m}_wii"] = {
                "platform": "dolphin",
                "entropy_policy": "production_fail_closed",
                "raw_line": line,
                "metrics": kv,
                "extracted_file": m_path,
                "dolphin": ent_run,
                "suite_exit_file": ent_exit_txt,
                "pass": (
                    ent_run["exit_code"] == 0
                    and ent_run["liveness_ok"]
                    and ent_exit_txt == "EXIT=0"
                    and kv.get("FAIL") == "0"
                    and int(kv.get("PASS", "0")) > 0
                ),
            }

        # Parity comparisons (host vs Dolphin Wii)
        pairs = [
            ("phase0", "phase0_host", "phase0_wii"),
            ("phase1a_r1", "phase1a_r1_host", "phase1a_r1_wii"),
            ("phase1a_r2", "phase1a_r2_host", "phase1a_r2_wii"),
            ("entropy_m3_seeded", "entropy_m3_host", "entropy_m3_wii"),
            ("entropy_m4_missing_seed", "entropy_m4_host", "entropy_m4_wii"),
        ]
        expected = {"phase0": ("180", "0x14fade06a1957295"),
                    "phase1a_r1": ("10", "0x5a8f8aeda900986d"),
                    "phase1a_r2": ("5", "0x3d243249fe41cb45"),
                    "entropy_m3_seeded": ("4", "0xbf71cf7bbd635641"),
                    "entropy_m4_missing_seed": ("3", "0x1cf4bc1cefbaa6fa")}
        self.parity_comparisons = []
        all_match = True
        for name, hk, wk in pairs:
            hp = self.suites[hk]["metrics"].get("PARITY")
            wp = self.suites[wk]["metrics"].get("PARITY")
            hpass = self.suites[hk]["metrics"].get("PASS")
            wpass = self.suites[wk]["metrics"].get("PASS")
            matched = (hp == wp == expected[name][1] and hpass == wpass == expected[name][0])
            if not matched:
                all_match = False
            self.parity_comparisons.append({
                "suite": name,
                "host_pass": hpass,
                "wii_pass": wpass,
                "host_parity": hp,
                "wii_parity": wp,
                "match": matched,
            })
        self.report["parity_comparisons"] = self.parity_comparisons

        all_suites_pass = all(s["pass"] for s in self.suites.values())
        self.report["overall_pass"] = all_suites_pass and all_match

    def write_reports(self):
        self.report["finished_utc"] = utc_now()
        json_path = os.path.join(self.out_dir, "report.json")
        with open(json_path, "w", encoding="utf-8") as f:
            json.dump(self.report, f, indent=2)

        git_info = getattr(self, "git_info", {})
        tc_info = getattr(self, "toolchain_info", {})
        prov_info = getattr(self, "prov_info", {})
        mb_info = getattr(self, "mbedtls_info", {})

        lines = [
            f"# Hermes/u Regression Report (`{self.run_id}`)",
            "",
            f"- **Overall:** {'PASS' if self.report['overall_pass'] else 'FAIL'}",
            f"- **Started / Finished (UTC):** `{self.report['started_utc']}` / `{self.report['finished_utc']}`",
            f"- **Git commit archived:** `{git_info.get('archived_commit')}` (branch `{git_info.get('checkout_branch')}`, dirty=`{git_info.get('working_tree_dirty')}`)",
            "- **Execution scope:** macOS host native + Dolphin emulation Wii (`physical_hardware=false`, `live_inference=false`).",
            "",
            "## Toolchain & Provenance",
            "",
            f"- Build image: `{tc_info.get('wii_image')}` (index `{tc_info.get('wii_image_index_digest')}`, manifest `{tc_info.get('wii_image_manifest_digest')}`, pin_verified=`{tc_info.get('wii_image_pin_verified')}`)",
            f"- Container CLI: `{tc_info.get('container_cli')}`",
            f"- Dolphin: `{tc_info.get('dolphin_version')}`",
            f"- Host provenance dir present (`{HOST_PROVENANCE_DIR}`): `{prov_info.get('host_provenance_present')}`",
            f"- OCI rebuild kit (`{REBUILD_KIT_IMAGE}`): present=`{prov_info.get('rebuild_kit_present')}`, files_verified=`{prov_info.get('rebuild_kit_files_verified')}` (count=`{prov_info.get('rebuild_kit_file_count')}`)",
            f"- Mbed TLS `{mb_info.get('version')}`: mode=`{mb_info.get('source_mode')}`, tree_sha256=`{mb_info.get('tree_sha256')}`",
            "",
            "## Suite Results",
            "",
            "| Suite | Platform | Entropy Policy | Pass/Fail | Parity | Time (µs) | Handshake (µs) | Peak Heap (B) | Leak (B) | Status |",
            "|---|---|---|---|---|---:|---:|---:|---:|---|",
        ]
        for key, s in self.suites.items():
            kv = s["metrics"]
            lines.append(
                f"| `{key}` | {s['platform']} | `{s['entropy_policy']}` | "
                f"{kv.get('PASS', '?')}/{kv.get('FAIL', '?')} | `{kv.get('PARITY', '?')}` | "
                f"{kv.get('TIME_US', '-')} | {kv.get('HANDSHAKE_US', '-')} | "
                f"{kv.get('PEAK_BYTES', '-')} | {kv.get('LEAK_BYTES', '-')} | "
                f"{'PASS' if s['pass'] else 'FAIL'} |"
            )

        lines += ["", "## Key Artifacts", ""]
        for k in ("hm_test_wii.dol", "hm_p1a_wii_prod.dol", "hm_p1a_wii_test.dol", "hm_entropy_wii.dol", "fixture_ca_crt"):
            if k in self.artifacts:
                a = self.artifacts[k]
                lines.append(f"- `{k}`: `{a['bytes']}` B, SHA-256 `{a['sha256']}`")

        if self.blockers:
            lines += ["", "## Blockers & Caveats", ""]
            for b in self.blockers:
                lines.append(f"- {b}")

        md_path = os.path.join(self.out_dir, "SUMMARY.md")
        with open(md_path, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
        return json_path, md_path


def main():
    ap = argparse.ArgumentParser(description="Fresh-workspace regression harness for Hermes/u")
    ap.add_argument("--repo", default=os.path.dirname(SCRIPT_DIR), help="Path to hermes-micro git repo")
    ap.add_argument("--git-ref", default="HEAD", help="Git ref/commit to archive into fresh workspace (default: HEAD)")
    ap.add_argument("--out-dir", default=None, help="Output directory (default: fresh temp dir)")
    ap.add_argument("--image", default=PINNED_IMAGE, help=f"Offline devkitPPC image (default: {PINNED_IMAGE})")
    ap.add_argument("--allow-image-override", action="store_true", help="Allow non-pinned image digest")
    ap.add_argument("--dolphin", default=DOLPHIN_BIN, help=f"Dolphin binary (default: {DOLPHIN_BIN})")
    ap.add_argument("--sd-size-mib", type=int, default=64, help="Fresh virtual WiiSD.raw size in MiB (default: 64)")
    ap.add_argument("--mbedtls-dir", default=None, help="Existing local Mbed TLS 3.6.8 directory (include/ + library/)")
    ap.add_argument("--mbedtls-tarball", default=None, help="Local mbedtls-3.6.8.tar.bz2 (SHA-256 verified)")
    ap.add_argument("--fetch-mbedtls", action="store_true", help="Download Mbed TLS 3.6.8 tarball (SHA-256 verified)")
    ap.add_argument("--verify-rebuild-kit", action="store_true", help="Run sha256sum -c inside devkitppc-void:rebuild-kit")
    args = ap.parse_args()

    h = Harness(args)

    def _on_sigterm(signum, frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, _on_sigterm)
    exit_code = 1
    try:
        h.collect_git_info()
        h.export_fresh_workspace()
        h.verify_toolchain_and_provenance()
        h.prepare_mbedtls()
        h.generate_certs_and_start_server()
        h.build_host_all()
        h.build_wii_all()
        h.run_all_suites()
        exit_code = 0 if h.report["overall_pass"] else 1
    except SystemExit as exc:
        h.blockers.append(f"Harness terminated early (exit {exc.code})")
        h.report["overall_pass"] = False
        exit_code = exc.code if isinstance(exc.code, int) else 1
    except Exception as exc:
        h.blockers.append(f"Harness error: {exc}")
        h.report["overall_pass"] = False
        print(f"REGRESSION_ERROR: {exc}", file=sys.stderr)
        exit_code = 1
    finally:
        h.stop_server()
        json_path, md_path = h.write_reports()

    status = "PASS" if h.report["overall_pass"] else "FAIL"
    print(f"REGRESSION_{status} out_dir={h.out_dir} report={json_path} summary={md_path}")
    sys.exit(exit_code)


if __name__ == "__main__":
    main()
