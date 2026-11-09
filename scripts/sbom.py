#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate SPDX 2.3 JSON SBOMs, separately for the platform and for each app.

  sbom.py platform --build <zephyr build dir> --out platform.spdx.json
  sbom.py app --app <apps/<name>> --pkg <name>.pkg --out app.spdx.json

The platform SBOM lists the Zephyr tree (git revision), the modules that
took part in the build (from the build's zephyr_modules.txt), Monocypher
and this repository.  The app SBOM lists the app sources, the SDK runtime
and the signed package (with its SHA-512 content hash), so an app can be
tracked independently of the platform image it runs on.
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def git_rev(path):
    try:
        return subprocess.check_output(["git", "-C", path, "rev-parse", "HEAD"], text=True,
                                       stderr=subprocess.DEVNULL).strip()
    except Exception:
        return "unknown"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()


def sources_sha256(app):
    """One checksum over an application's sources: main.c for a C application;
    for a Rust one every file of src/ and the Cargo.toml template, in path order,
    each as its relative path and its own SHA-256 (the SPDX package
    verification-code idea, in SHA-256)."""
    main_c = os.path.join(app, "main.c")
    if os.path.exists(main_c):
        return sha256(main_c)
    files = [os.path.join(app, "Cargo.toml.in")]
    for top, _, names in os.walk(os.path.join(app, "src")):
        files += [os.path.join(top, n) for n in names]
    h = hashlib.sha256()
    for f in sorted(x for x in files if os.path.exists(x)):
        h.update(f"{os.path.relpath(f, app)} {sha256(f)}\n".encode())
    return h.hexdigest()


def doc(name):
    return {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": name,
        "documentNamespace": f"https://signal-slot.io/spdx/{name}-{uuid.uuid4()}",
        "creationInfo": {
            "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "creators": ["Tool: mcui-sbom.py"],
        },
        "packages": [],
        "relationships": [],
    }


def pkg(d, spdx_id, name, version, license_, supplier="Organization: Signal Slot Inc.", checksum=None, download="NOASSERTION"):
    p = {
        "SPDXID": spdx_id, "name": name, "versionInfo": version, "supplier": supplier,
        "downloadLocation": download, "filesAnalyzed": False,
        "licenseConcluded": license_, "licenseDeclared": license_, "copyrightText": "NOASSERTION",
    }
    if checksum:
        p["checksums"] = [{"algorithm": "SHA256", "checksumValue": checksum}]
    d["packages"].append(p)
    return spdx_id


def rel(d, a, typ, b):
    d["relationships"].append({"spdxElementId": a, "relationshipType": typ, "relatedSpdxElement": b})


def cmd_platform(a):
    d = doc("mcui-platform")
    root = pkg(d, "SPDXRef-mcui", "mcui-platform", git_rev(ROOT), "Apache-2.0")
    rel(d, "SPDXRef-DOCUMENT", "DESCRIBES", root)
    zephyr_base = os.environ.get("ZEPHYR_BASE")
    cache = os.path.join(a.build, "CMakeCache.txt")
    if os.path.exists(cache):
        for line in open(cache):
            if line.startswith("ZEPHYR_BASE:") or line.startswith("ZEPHYR_BASE="):
                zephyr_base = line.split("=", 1)[1].strip()
    if zephyr_base:
        z = pkg(d, "SPDXRef-zephyr", "zephyr", git_rev(zephyr_base), "Apache-2.0",
                supplier="Organization: Zephyr Project", download="https://github.com/zephyrproject-rtos/zephyr")
        rel(d, root, "DEPENDS_ON", z)
    mods = os.path.join(a.build, "zephyr_modules.txt")
    if os.path.exists(mods):
        for line in open(mods):
            parts = line.strip().strip('"').split('":"')
            if len(parts) >= 2:
                name, path = parts[0], parts[1].rstrip('"')
                if name == "mcui":
                    continue
                m = pkg(d, f"SPDXRef-mod-{name}", name, git_rev(path), "NOASSERTION", supplier="NOASSERTION")
                rel(d, root, "DEPENDS_ON", m)
    mono = pkg(d, "SPDXRef-monocypher", "monocypher", "4.0.3", "BSD-2-Clause OR CC0-1.0",
               supplier="Person: Loup Vaillant", download="https://github.com/LoupVaillant/Monocypher")
    rel(d, root, "CONTAINS", mono)
    elf = os.path.join(a.build, "zephyr", "zephyr.elf")
    if os.path.exists(elf):
        img = pkg(d, "SPDXRef-image", "supervisor-image", git_rev(ROOT), "Apache-2.0", checksum=sha256(elf))
        rel(d, root, "GENERATES", img)
    json.dump(d, open(a.out, "w"), indent=2)
    print(f"wrote {a.out} ({len(d['packages'])} packages)")


def cmd_app(a):
    manifest = json.load(open(os.path.join(a.app, "app.json")))
    d = doc(f"mcui-app-{manifest['app_id']}")
    root = pkg(d, "SPDXRef-app", manifest["app_id"], manifest["version"], "Apache-2.0")
    rel(d, "SPDXRef-DOCUMENT", "DESCRIBES", root)
    src = pkg(d, "SPDXRef-app-src", f"{manifest['app_id']}-sources", git_rev(ROOT), "Apache-2.0",
              checksum=sources_sha256(a.app))
    rel(d, root, "CONTAINS", src)
    rt = pkg(d, "SPDXRef-sdk-runtime", "mcui-sdk-runtime", git_rev(ROOT), "Apache-2.0",
             checksum=sha256(os.path.join(ROOT, "sdk", "runtime", "runtime.c")))
    rel(d, root, "CONTAINS", rt)
    abi = pkg(d, "SPDXRef-abi", "mcui-abi", f"{manifest.get('abi', [1, 0])[0]}.{manifest.get('abi', [1, 0])[1]}", "Apache-2.0")
    rel(d, root, "DEPENDS_ON", abi)
    if a.pkg and os.path.exists(a.pkg):
        p = pkg(d, "SPDXRef-package", os.path.basename(a.pkg), manifest["version"], "Apache-2.0", checksum=sha256(a.pkg))
        d["packages"][-1]["comment"] = "signed application package; capabilities: " + ",".join(manifest.get("capabilities", []))
        rel(d, root, "GENERATES", p)
    json.dump(d, open(a.out, "w"), indent=2)
    print(f"wrote {a.out} ({len(d['packages'])} packages)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("platform"); s.add_argument("--build", required=True); s.add_argument("--out", required=True); s.set_defaults(fn=cmd_platform)
    s = sub.add_parser("app"); s.add_argument("--app", required=True); s.add_argument("--pkg"); s.add_argument("--out", required=True); s.set_defaults(fn=cmd_app)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
