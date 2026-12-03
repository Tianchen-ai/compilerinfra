"""Reader for an observed final artifact issued by the native product compiler."""
import hashlib
import json


def package_emitted(report, payload):
    """Transport a final trace result, including one resumed from a checkpoint."""
    header = {
        **report.get("identity", {}),
        "compilation_id": report["compilation_id"],
        "exit": report["exit"],
    }
    for key in ("artifact_sha256", "root_sha256", "numerical_permissions", "fingerprint",
                "replayed_from", "configuration"):
        if key in report:
            header[key] = report[key]
    data = json.dumps(header).encode()
    return b"CIMEAS1\n" + str(len(data)).encode() + b"\n" + data + payload


def unpack(contents):
    magic, length, body = contents.split(b"\n", 2)
    if magic != b"CIMEAS1" or not length.isdigit() or int(length) > len(body):
        raise ValueError("invalid measured artifact header")
    size = int(length)
    header, payload = json.loads(body[:size]), body[size:]
    if header.get("artifact_sha256") and hashlib.sha256(payload).hexdigest() != header["artifact_sha256"]:
        raise ValueError("measured artifact payload differs from header")
    header["package_sha256"] = hashlib.sha256(contents).hexdigest()
    return header, payload


def numerical_permissions(package_or_header):
    """Return the resolved IR numerical_permissions block from a CIMEAS1 package or unpacked header."""
    header = (
        unpack(package_or_header)[0]
        if isinstance(package_or_header, (bytes, bytearray, memoryview))
        else package_or_header
    )
    perms = header.get("numerical_permissions")
    if not isinstance(perms, dict):
        raise ValueError("artifact header does not carry numerical_permissions")
    return perms


def _single_header_provenance(header, *, from_package=False):
    source = (
        "CIMEAS1"
        if (from_package or ("package_sha256" in header) or ("root_sha256" in header and "artifact_sha256" in header))
        else "compile_runtime"
    )
    prov_block = header.get("provenance") if isinstance(header.get("provenance"), dict) else {}
    fp = header.get("fingerprint")
    if not isinstance(fp, dict):
        fp = prov_block.get("fingerprint") if isinstance(prov_block.get("fingerprint"), dict) else {}
    root_fp = fp.get(".") if isinstance(fp.get("."), dict) else {}
    prod_meta = prov_block.get("product") if isinstance(prov_block.get("product"), dict) else {}
    ci_meta = prov_block.get("compilerinfra") if isinstance(prov_block.get("compilerinfra"), dict) else {}
    artifact = {"source": source}
    for key in ("exit", "compilation_id", "compiler_candidate", "artifact_sha256", "package_sha256", "root_sha256"):
        if header.get(key):
            artifact[key] = header[key]
    product = {}
    if prod_meta.get("name"):
        product["name"] = prod_meta["name"]
    if prod_meta.get("version"):
        product["version"] = prod_meta["version"]
    if root_fp.get("revision"):
        product["revision"] = root_fp["revision"]
    if root_fp.get("changes"):
        product["changes"] = root_fp["changes"]
    if fp:
        product["fingerprint"] = fp
    if product:
        product["source"] = source
    out = {"artifact": artifact}
    if product:
        out["product"] = product
    if ci_meta:
        out["compilerinfra"] = {**ci_meta, "source": source}
    if isinstance(header.get("library"), dict):
        out.setdefault("product", {}).update(header["library"])
    if isinstance(header.get("downstream_toolchains"), dict):
        out["downstream_toolchains"] = dict(header["downstream_toolchains"])
    return out


def artifact_provenance(package_or_header):
    """Extract build and toolchain provenance from a CIMEAS1 package, header, or sequence receipt."""
    if isinstance(package_or_header, (bytes, bytearray, memoryview)):
        header, _ = unpack(package_or_header)
        return _single_header_provenance(header, from_package=True)
    if not isinstance(package_or_header, dict):
        raise TypeError("expected CIMEAS1 package bytes or receipt/header dict")
    steps = package_or_header.get("steps")
    if not isinstance(steps, list):
        return _single_header_provenance(package_or_header, from_package=False)
    parsed = [_single_header_provenance(s, from_package=False) for s in steps if isinstance(s, dict)]
    if not parsed:
        return {}
    first = dict(parsed[0])
    first_art = dict(first.get("artifact", {}))
    first_art["step_count"] = len(parsed)
    first_art["step_artifacts"] = [p["artifact"] for p in parsed if "artifact" in p]
    first["artifact"] = first_art
    revs = []
    for p in parsed:
        rev = (p.get("product") or {}).get("revision")
        if rev and rev not in revs:
            revs.append(rev)
    if len(revs) > 1:
        prod = dict(first.get("product") or {})
        prod["inconsistent_revisions"] = revs
        first["product"] = prod
    toolchains = {}
    for p in parsed:
        toolchains.update(p.get("downstream_toolchains") or {})
    if isinstance(package_or_header.get("downstream_toolchains"), dict):
        toolchains.update(package_or_header["downstream_toolchains"])
    if toolchains:
        first["downstream_toolchains"] = toolchains
    if isinstance(package_or_header.get("library"), dict):
        prod = dict(first.get("product") or {})
        prod.update(package_or_header["library"])
        first["product"] = prod
    return first
