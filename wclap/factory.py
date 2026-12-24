#!/usr/bin/env python3
"""factory.py <resources/data> <out> [--third-party]: copies Surge's factory data into the bundle, with the manifest
webclap-ui-worker.js mounts it from: {"files": [[path, size], ...]}."""
import json
import os
import shutil
import sys

source, out = sys.argv[1:3]
skip = set() if "--third-party" in sys.argv[3:] else {"patches_3rdparty", "wavetables_3rdparty", "impulses_3rdparty"}
shutil.rmtree(out, ignore_errors=True)
files = []
for folder, folders, names in os.walk(source):
    if folder == source:
        folders[:] = [name for name in folders if name not in skip]
    if folder == os.path.join(source, "skins"):
        folders[:] = [name for name in folders if name != "Tutorials"]  # for people who draw skins, with fonts of others
    folders.sort()
    for name in sorted(names):
        if name == ".DS_Store":
            continue
        path = os.path.join(folder, name)
        relative = os.path.relpath(path, source).replace(os.sep, "/")
        os.makedirs(os.path.dirname(os.path.join(out, relative)), exist_ok=True)
        shutil.copyfile(path, os.path.join(out, relative))
        files.append([relative, os.path.getsize(path)])
with open(os.path.join(out, "manifest.json"), "w") as manifest:
    json.dump({"files": files}, manifest, separators=(",", ":"))
print(f"factory data: {len(files)} files, {sum(size for _, size in files) / 1e6:.0f} MB")
