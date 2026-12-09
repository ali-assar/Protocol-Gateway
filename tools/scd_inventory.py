#!/usr/bin/env python3
"""Turn an SCL Communication section and dataset attributes into reviewable input drafts."""

import argparse
import csv
import ipaddress
import json
from pathlib import Path
import xml.etree.ElementTree as ET


def inventory(path):
    root = ET.parse(path).getroot()
    for element in root.iter():
        element.tag = element.tag.rsplit("}", 1)[-1]
    if root.tag != "SCL":
        raise ValueError("expected an SCL document")
    definitions = {ied.attrib["name"]: ied for ied in root.findall("IED")}
    endpoints = []
    points = {}
    seen = set()
    for connected in root.findall("./Communication/SubNetwork/ConnectedAP"):
        ied, ap = connected.get("iedName"), connected.get("apName")
        if ied not in definitions or not ap:
            continue
        address = next((p.text.strip() for p in connected.findall("./Address/P")
                        if p.get("type") == "IP" and p.text), None)
        if not address:
            continue
        host = str(ipaddress.ip_address(address))
        alias = f"{ied}:{ap}"
        if len(alias) >= 64 or (alias, host) in seen:
            continue
        if any(e["alias"] == alias for e in endpoints):
            raise ValueError(f"{alias} has more than one address; select the intended network in the SCL")
        access = next((a for a in definitions[ied].findall("AccessPoint") if a.get("name") == ap), None)
        if access is None:
            continue
        seen.add((alias, host))
        endpoints.append({"alias": alias, "host": host})
        devices = {ld.get("inst"): ld.get("ldName") or ied + ld.get("inst", "")
                   for ld in access.findall("./Server/LDevice")}
        for ld in access.findall("./Server/LDevice"):
            for fcda in ld.findall(".//DataSet/FCDA"):
                fc, da, do = (fcda.get(k) for k in ("fc", "daName", "doName"))
                if fc not in ("ST", "MX") or not da or not do or fcda.get("ix") is not None:
                    continue
                domain = devices.get(fcda.get("ldInst") or ld.get("inst"))
                if not domain or not fcda.get("lnClass"):
                    continue
                ln = fcda.get("prefix", "") + fcda.get("lnClass") + fcda.get("lnInst", "")
                ref = f"{domain}/{ln}.{do}.{da}"
                if len(ref) >= 160 or "," in ref or "," in alias:
                    continue
                points[(alias, fc, ref)] = (ref, "mms", alias, fc, "", "", "", 0, 1, 0)
    return endpoints, points.values()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scd", type=Path)
    parser.add_argument("directory", type=Path, help="directory for the two new draft files")
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    try:
        endpoints, points = inventory(args.scd)
        if not endpoints:
            raise ValueError("no named IED access points with IP addresses found")
        config = args.directory / "mms-sources.draft.json"
        mapping = args.directory / "mms-points.draft.csv"
        if config.exists() or mapping.exists():
            raise ValueError("draft files already exist")
        with config.open("x") as f:
            json.dump({"ieds": endpoints}, f, indent=2)
            f.write("\n")
        with mapping.open("x", newline="") as f:
            writer = csv.writer(f)
            writer.writerow(("iec_status_path", "source", "ied_alias", "remote_fc",
                             "common_address", "ioa", "status_type_id", "iec101", "iec104", "enabled"))
            writer.writerows(points)
    except (OSError, KeyError, ValueError, ET.ParseError) as error:
        parser.exit(1, f"SCD inventory: {error}\n")


if __name__ == "__main__":
    main()
