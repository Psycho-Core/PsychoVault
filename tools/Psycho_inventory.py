"""The settings inventory the generators read: the legacy capture plus the controls PsychoVault added itself
(docs/Psycho_added-controls.json), merged so the legacy file stays exactly what was captured."""
from __future__ import annotations
import json
import pathlib

ROOT = pathlib.Path(__file__).resolve().parents[1]
LEGACY = ROOT / "docs/reference/legacy-inventory.json"
ADDED = ROOT / "docs/Psycho_added-controls.json"


def load_inventory() -> dict:
    inventory = json.loads(LEGACY.read_text(encoding="utf-8"))
    added = json.loads(ADDED.read_text(encoding="utf-8"))
    by_id = {category["id"]: category for category in inventory["settingsCategories"]}
    for category in added.get("settingsCategories", []):
        target = by_id[category["id"]]
        known = {control["id"] for control in target["controls"]}
        for control in category["controls"]:
            if control["id"] in known:
                raise SystemExit(f"added control {control['id']} already exists in the legacy inventory")
            target["controls"].append(control)
    inventory["defaultSettings"].update(added.get("defaultSettings", {}))
    return inventory
