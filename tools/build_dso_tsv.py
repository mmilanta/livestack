#!/usr/bin/env python3
"""Build compact data/dso.tsv from OpenNGC NGC.csv and addendum.csv."""

import csv
import re
import sys


EXCLUDED_TYPES = {"NonEx", "Dup", "*", "**", "***", "Other"}

TYPE_LABELS = {
    "G": "Galaxy",
    "GCl": "Globular Cluster",
    "OCl": "Open Cluster",
    "Cl+N": "Cluster + Nebula",
    "Neb": "Nebula",
    "PN": "Planetary Nebula",
    "HII": "HII Nebula",
    "EmN": "Emission Nebula",
    "RfN": "Reflection Nebula",
    "SNR": "Supernova Remnant",
    "DrkN": "Dark Nebula",
    "*Ass": "Star Association",
    "GGroup": "Galaxy Group",
    "GPair": "Galaxy Pair",
    "GTrpl": "Galaxy Triplet",
    "Nova": "Nova",
}


def parse_ra_deg(s: str):
    parts = s.strip().split(":")
    if len(parts) != 3:
        return None
    h, m, sec = float(parts[0]), float(parts[1]), float(parts[2])
    return (h + m / 60.0 + sec / 3600.0) * 15.0


def parse_dec_deg(s: str):
    s = s.strip()
    if not s:
        return None
    sign = -1.0 if s[0] == "-" else 1.0
    if s[0] in "+-":
        s = s[1:]
    parts = s.split(":")
    if len(parts) != 3:
        return None
    d, m, sec = float(parts[0]), float(parts[1]), float(parts[2])
    return sign * (d + m / 60.0 + sec / 3600.0)


def normalize_id(raw: str) -> str:
    raw = raw.strip()
    m = re.match(r"^([A-Za-z]+)0*(\d+.*)$", raw)
    if m:
        return f"{m.group(1)}{m.group(2)}"
    return raw


def parse_float(s: str, default: float) -> float:
    s = s.strip()
    if not s:
        return default
    try:
        return float(s)
    except ValueError:
        return default


def load_openngc(paths):
    entries = []
    seen_ids = set()
    for path in paths:
        with open(path, newline="", encoding="utf-8") as f:
            reader = csv.DictReader(f, delimiter=";")
            for row in reader:
                obj_type = (row.get("Type") or "").strip()
                m_raw = (row.get("M") or "").strip()
                messier = f"M{int(m_raw)}" if m_raw.isdigit() else ""
                if obj_type in EXCLUDED_TYPES and not messier:
                    continue
                ra = parse_ra_deg(row.get("RA") or "")
                dec = parse_dec_deg(row.get("Dec") or "")
                if ra is None or dec is None:
                    continue
                obj_id = normalize_id(row.get("Name") or "")
                if not obj_id or obj_id in seen_ids:
                    continue
                seen_ids.add(obj_id)

                common = (row.get("Common names") or "").strip()
                # Clean tabs/newlines from text fields
                common = re.sub(r"\s+", " ", common).replace("\t", " ")
                # Format multiple names nicely
                common = ", ".join(c.strip() for c in common.split(",") if c.strip())

                const = (row.get("Const") or "").strip()
                vmag = parse_float(row.get("V-Mag") or "", 99.0)
                if vmag >= 99.0:
                    vmag = parse_float(row.get("B-Mag") or "", 99.0)
                majax = parse_float(row.get("MajAx") or "", 0.0)
                m_num = int(m_raw) if m_raw.isdigit() else 9999
                entries.append({
                    "id": obj_id,
                    "messier": messier,
                    "m_num": m_num,
                    "common": common,
                    "type": obj_type,
                    "const": const,
                    "ra": ra,
                    "dec": dec,
                    "vmag": vmag,
                    "majax": majax,
                })

    # Sort: Messier objects first (M1..M110), then named objects by magnitude,
    # then remaining catalog objects by magnitude.
    entries.sort(key=lambda e: (
        0 if e["messier"] else (1 if e["common"] else 2),
        e["m_num"],
        e["vmag"],
        e["id"],
    ))
    return entries


def main():
    if len(sys.argv) < 3:
        print("usage: build_dso_tsv.py <out_dso.tsv> <NGC.csv> [addendum.csv ...]", file=sys.stderr)
        sys.exit(1)
    out_path = sys.argv[1]
    entries = load_openngc(sys.argv[2:])
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("id\tmessier\tcommon\ttype\tconst\tra_deg\tdec_deg\tvmag\tmajax_arcmin\n")
        for e in entries:
            f.write(
                f"{e['id']}\t{e['messier']}\t{e['common']}\t{e['type']}\t{e['const']}\t"
                f"{e['ra']:.6f}\t{e['dec']:.6f}\t{e['vmag']:.2f}\t{e['majax']:.2f}\n"
            )
    messier_count = sum(1 for e in entries if e["messier"])
    named_count = sum(1 for e in entries if e["common"])
    print(f"Wrote {out_path}: {len(entries)} DSOs ({messier_count} Messier, {named_count} with common names)")


if __name__ == "__main__":
    main()
