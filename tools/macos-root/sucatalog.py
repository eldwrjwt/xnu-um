#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""sucatalog.py CATALOG[.gz] [--fetch-dist DIR] [--json OUT]

List macOS full installers (products with an InstallAssistant.pkg package) in an Apple software update
catalog. Parses the plist only; with --fetch-dist DIR it downloads each product's English .dist (plain
HTTPS GET to Apple's public CDN, via curl) to read the version/build, which the catalog's
ServerMetadata does not always carry.
"""
import argparse, gzip, json, os, plistlib, re, subprocess, sys


def load(path):
    raw = open(path, "rb").read()
    if raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    return plistlib.loads(raw)


def dist_info(text):
    info = {}
    for k in ("VERSION", "BUILD"):
        m = re.search(r"<key>%s</key>\s*<string>([^<]*)</string>" % k, text)
        if m:
            info[k.lower()] = m.group(1)
    m = re.search(r"<title>([^<]*)</title>", text)
    if m:
        info["title"] = m.group(1)
    m = re.search(r'auxinfo>.*?</auxinfo', text, re.S)
    return info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("catalog")
    ap.add_argument("--fetch-dist", metavar="DIR")
    ap.add_argument("--json")
    a = ap.parse_args()
    cat = load(a.catalog)
    out = []
    for pid, p in cat.get("Products", {}).items():
        pkgs = p.get("Packages", [])
        ia = [k for k in pkgs if k.get("URL", "").endswith("InstallAssistant.pkg")]
        if not ia:
            continue
        ent = {"product": pid, "post_date": str(p.get("PostDate")),
               "packages": [{"url": k.get("URL"), "size": k.get("Size"), "digest": k.get("Digest"),
                             "integrity": k.get("IntegrityDataURL"), "integrity_size": k.get("IntegrityDataSize"),
                             "meta": k.get("MetadataURL")} for k in pkgs],
               "extended_meta": p.get("ExtendedMetaInfo", {}),
               "dists": p.get("Distributions", {})}
        d = ent["dists"].get("English") or ent["dists"].get("en")
        if a.fetch_dist and d:
            os.makedirs(a.fetch_dist, exist_ok=True)
            fn = os.path.join(a.fetch_dist, pid + ".English.dist")
            if not os.path.exists(fn):
                subprocess.run(["curl", "-sS", "-f", "-o", fn, d], check=True)
            ent.update(dist_info(open(fn, encoding="utf-8", errors="replace").read()))
        out.append(ent)
    out.sort(key=lambda e: e["post_date"])
    for e in out:
        ia = [k for k in e["packages"] if k["url"].endswith("InstallAssistant.pkg")][0]
        print("%-12s %s ver=%-8s build=%-9s size=%s %s" % (e["product"], e["post_date"][:10], e.get("version", "?"),
              e.get("build", "?"), ia["size"], e.get("title", "")))
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1, default=str)


if __name__ == "__main__":
    main()
