"""Read-only component discovery queries for compiler development."""

from __future__ import annotations

from typing import Any


def query_components(
    scope,
    compiler: str = "base",
    unit: str | None = None,
    kind: str | None = None,
    exit_filter: str | None = None,
    boundary: str | None = None,
    operation: str | None = None,
) -> dict[str, Any]:
    """Return registered compiler components matching the requested filters."""
    key = scope.key(compiler)
    desc = scope.values[key].description
    all_components = desc.get("components", {})
    units = desc.get("units", {})
    exits = desc.get("exits", {})
    locations = scope.source_locations(compiler)

    if exit_filter is not None and exit_filter not in exits:
        raise ValueError(f"unknown exit {exit_filter!r}")
    exit_path = set(exits[exit_filter].get("path", [])) if exit_filter else None
    exit_owner = f"exits/{exit_filter}" if exit_filter else None

    matched: dict[str, dict[str, Any]] = {}
    for cid, meta in sorted(all_components.items()):
        comp_unit = meta.get("unit", "")
        owner = units.get(comp_unit, {}).get("owner", comp_unit)
        if unit is not None and comp_unit != unit and owner != unit:
            continue
        if kind is not None and meta.get("kind") != kind:
            continue
        if boundary is not None and meta.get("at") != boundary:
            continue
        if operation is not None:
            roots = meta.get("operations", [meta.get("operation")])
            if operation not in roots and "*" not in roots:
                continue
        if exit_filter is not None:
            at = meta.get("at", "")
            if owner.startswith("exits/"):
                if owner != exit_owner:
                    continue
            elif at and exit_path is not None and at not in exit_path:
                continue
        entry = dict(meta)
        if cid in locations:
            entry["source"] = locations[cid]
        matched[cid] = entry

    return {
        "candidate": key,
        "count": len(matched),
        "components": matched,
    }
