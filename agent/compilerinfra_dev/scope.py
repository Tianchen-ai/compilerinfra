"""Installed compiler candidates, each retaining its own build and effective configuration."""

from dataclasses import dataclass
from importlib import import_module
import inspect
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from uuid import uuid4
from compilerinfra.tree import relative, tree
from .source import Snapshot, adoption_lock, applied, build
from compilerinfra.installation import publish
from .worker import Worker
from compilerinfra.observations import Observations


def _discover_installed_library(workspace: Path) -> Path | None:
    """Locate an installed `lib<product>.so` for `workspace/product.json` when `--library` is omitted."""
    product_json = workspace / "product.json"
    if not product_json.is_file():
        return None
    try:
        prod_name = json.loads(product_json.read_text(encoding="utf-8")).get("name", "").strip()
    except Exception:
        return None
    if not prod_name:
        return None
    so_name = f"lib{prod_name}.so"
    candidates: list[Path] = []
    for env_key in ("COMPILERINFRA_LIBRARY", f"{prod_name.upper()}_LIBRARY"):
        raw = os.environ.get(env_key, "").strip()
        if raw:
            candidates.append(Path(raw).expanduser())
    try:
        mod = import_module(prod_name)
        mod_file = getattr(mod, "__file__", None)
        if mod_file:
            pkg_dir = Path(mod_file).resolve().parent
            candidates.append(pkg_dir / "_bundled" / "lib" / so_name)
            if len(pkg_dir.parents) >= 3:
                candidates.append(pkg_dir.parents[2] / so_name)
    except Exception:
        pass
    candidates.append(Path(sys.prefix) / "lib" / so_name)
    for cand in candidates:
        if cand.is_file():
            # Preserve the public `lib<product>.so` filename so `load_base` locates `<product>.assets`.
            return cand.parent.resolve() / cand.name
    return None


@dataclass
class Candidate:
    worker: Worker
    snapshot: Snapshot | None
    description: dict
    parent: str | None
    changes: list
    before_revert: tuple | None = None


class Scope:
    def __init__(self, workspace, output_dir, library, profile):
        self.workspace = Path(workspace).resolve()
        self.outputs = Path(output_dir).resolve()
        resolved_library = (
            Path(library).parent.resolve() / Path(library).name
            if library
            else _discover_installed_library(self.workspace)
        )
        self.private = None
        self.profile = profile
        self.library = resolved_library
        self.observations = Observations()
        self.values = {}
        self.owned = {}
        self.base_key = None
        if self.library:
            self.load_base()

    @property
    def root(self):
        if self.private is not None:
            return Path(self.private.name)
        if self.profile == "development" and self.outputs.is_relative_to(self.workspace):
            rel = self.outputs.relative_to(self.workspace) / ".compiler-scope"
            if subprocess.run(
                ["git", "-C", self.workspace, "check-ignore", "-q", str(rel)]
            ).returncode:
                raise ValueError(
                    f"place --output-dir outside product sources or in a Git-ignored directory: {self.outputs}"
                )
        self.outputs.mkdir(parents=True, exist_ok=True)
        self.private = TemporaryDirectory(dir=self.outputs, prefix=".compiler-")
        return Path(self.private.name)

    def load_base(self):
        key = uuid4().hex
        worker = Worker(self.library, self.profile)
        try:
            desc = worker.call("open", key, configuration={})
            if self.profile == "development":
                worker.call("activate", key)
        except BaseException:
            worker.close()
            raise
        self.values[key] = Candidate(worker, None, desc, None, [])
        self.owned[worker] = None
        self.base_key = key

    def _pin_install(self):
        key = self.base_key
        worker = self.values[key].worker
        if self.owned[worker] is not None:
            return
        # Pin the library inode and its installed assets for the lifetime of
        # this build. A later adoption can replace the public installation.
        folder = self.root / key
        pinned = folder / "baseline" / self.library.parent.name
        pinned.parent.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(dir=pinned.parent) as stage:
            dest = Path(stage) / pinned.name
            dest.mkdir()
            for file in self.library.parent.iterdir():
                if file == self.library or file.name == self.library.name + ".python":
                    shutil.copy2(file, dest / file.name)
                elif file.name in {
                    self.library.name.removeprefix("lib").split(".so")[0] + suffix
                    for suffix in (".assets", ".plugins")
                }:
                    shutil.copytree(file, dest / file.name)
                else:
                    (dest / file.name).symlink_to(file)
            dest.rename(pinned)
        # The live handle retains its loaded modules and checkpoint history.
        # External measurements now open the matching private installation.
        private_library = pinned / self.library.name
        try:
            worker.call("pin", key, library=str(private_library))
        except BaseException:
            shutil.rmtree(pinned)
            raise
        worker.library = private_library
        self.owned[worker] = folder

    def _derivation_sources(self, key):
        base = self.values[self.base_key]
        if base.snapshot is None:
            self._pin_install()
            roots = {k: Path(p) for k, p in tree(self.workspace)["packages"].items()}
            folder = self.root / self.base_key / uuid4().hex
            base.snapshot = Snapshot(folder, roots)
        c = self.values[key]
        if c.before_revert is not None:
            # A fresh scope can revert before its first derivation. Rebuild
            # the previous source basis only if someone derives that handle.
            restored, patches = c.before_revert
            c.snapshot = restored.snapshot.derive(self.root / uuid4().hex, patches, reverse=True)
            c.before_revert = None

    def key(self, id):
        k = self.base_key if id == "base" else id
        if k not in self.values:
            raise ValueError(
                f"unknown compiler {id}; open an installed product with --library"
            )
        return k

    def source_locations(self, id):
        candidate = self.values[self.key(id)]
        layout = candidate.description
        roots = {
            k: (self.workspace / path).resolve()
            for k, path in layout["packages"].items()
        }
        if (
            candidate.snapshot
            and candidate.snapshot is not self.values[self.base_key].snapshot
        ):
            roots = candidate.snapshot.roots
        locations = {}
        for name, registration in layout["components"].items():
            unit = layout["units"][registration["unit"]]
            package = unit["package"]
            if registration["file"].startswith("@generated/"):
                locations[name] = {
                    "generated": True,
                    "file": registration["file"],
                    "line": registration["line"],
                }
                continue
            local = os.path.relpath(registration["file"], layout["packages"][package])
            locations[name] = {
                "file": str(roots[package] / local),
                "line": registration["line"],
            }
        return locations

    def derive(self, parent, configuration, patch, extensions):
        base_key = self.key(parent)
        self._derivation_sources(base_key)
        base = self.values[base_key]
        key = uuid4().hex
        folder = self.root / key
        changes = [*base.changes, configuration]
        worker, snap = base.worker, base.snapshot
        patches = dict(extensions or {})
        if patch:
            patches["."] = patch
        try:
            if patches:
                snap = snap.derive(folder, patches)
                lib = build(snap.roots, folder / "build", folder / "install")
                worker = Worker(lib, self.profile)
                desc = worker.call("open", key, changes=changes)
                self.owned[worker] = folder
            else:
                desc = worker.call(
                    "derive", key, parent=base_key, configuration=configuration
                )
            worker.call("activate", key)
            self.values[key] = Candidate(worker, snap, desc, base_key, changes)
        except BaseException:
            if worker is not base.worker:
                worker.close()
            elif not patches:
                # Derivation may have succeeded before an installed action failed to load.
                try:
                    worker.call("discard", key)
                except ValueError:
                    pass
            if folder.exists():
                shutil.rmtree(folder)
            raise
        return key

    def discard(self, id):
        key = self.key(id)
        if key == self.base_key:
            raise ValueError("the active baseline is in use")
        c = self.values[key]
        c.worker.call("discard", key)
        del self.values[key]
        if not any(x.worker is c.worker for x in self.values.values()):
            c.worker.close()
            folder = self.owned.pop(c.worker)
            if folder is not None and folder.exists():
                shutil.rmtree(folder)
        return key

    def adopt(self, id):
        key = self.key(id)
        c = self.values[key]
        folder = self.root / uuid4().hex
        with adoption_lock(self.workspace):
            self._derivation_sources(key)
            model = tree(self.workspace)
            if c.snapshot.initial != self.values[self.base_key].snapshot.initial:
                raise ValueError(
                    "candidate source diverged from the installed baseline"
                )
            roots = {k: Path(p) for k, p in model["packages"].items()}
            # Write configuration in a disposable snapshot to keep existing candidates immutable.
            snap = c.snapshot.derive(folder, {})
            patches = snap.delta(c.description["configuration"])
            reverse = snap.delta(c.description["configuration"], reverse=True)
            with applied(roots, patches):
                stage = folder / "install"
                lib = build(roots, folder / "build", stage)
                rel = relative(c.description["library"])
                prefix = self.library.parents[len(rel.parts) - 1]
                if (prefix / rel) != self.library:
                    raise ValueError(
                        "installed library does not match product install entry"
                    )
                if lib.relative_to(stage) != rel:
                    raise ValueError("install did not produce expected compiler library")
                history = prefix / ".compilerinfra" / (rel.name + ".revert")
                history.mkdir(parents=True, exist_ok=True)
                pointer = history / "previous"
                older = pointer.resolve() if pointer.exists() else None
                saved = history / uuid4().hex
                saved.mkdir()
                previous = self.base_key
                try:
                    with publish(stage, prefix, folder / "backup", rel, keep_install=saved / "install"):
                        self.load_base()
                        record = {"adopted":self.values[self.base_key].description["fingerprint"],
                                  "patches":{k:v.decode() for k,v in reverse.items()}}
                        (saved / "reverse.json").write_text(json.dumps(record))
                        link = saved / "next"
                        link.symlink_to(saved.name)
                        link.replace(pointer)
                except BaseException:
                    self.base_key = previous
                    shutil.rmtree(saved)
                    raise
                if older:
                    shutil.rmtree(older,ignore_errors=True)
            return {
                "base": self.base_key,
                "previous": previous,
                "library": str(self.library),
            }

    def revert(self):
        with adoption_lock(self.workspace):
            current = self.values[self.base_key].description
            model = tree(self.workspace)
            rel = relative(current["library"])
            prefix = self.library.parents[len(rel.parts)-1]
            pointer = prefix / ".compilerinfra" / (rel.name + ".revert") / "previous"
            if not pointer.is_symlink():
                raise ValueError("no previous adoption to revert")
            saved = pointer.resolve(strict=True)
            record = json.loads((saved / "reverse.json").read_text())
            roots = {k:Path(v) for k,v in model["packages"].items()}
            patches = {k:v.encode() for k,v in record["patches"].items()}
            self._pin_install()
            with TemporaryDirectory(dir=self.root,ignore_cleanup_errors=True) as tmp, applied(roots,patches):
                stage = Path(tmp) / "stage"
                shutil.copytree(saved / "install", stage)
                previous = self.base_key
                try:
                    with publish(stage, prefix, Path(tmp)/"backup", rel):
                        self.load_base()
                        pointer.unlink()
                except BaseException:
                    abandoned=self.base_key
                    self.base_key=previous
                    if abandoned!=previous:
                        candidate=self.values.pop(abandoned)
                        pinned=self.owned.pop(candidate.worker)
                        candidate.worker.close()
                        if pinned is not None:
                            shutil.rmtree(pinned,ignore_errors=True)
                    raise
                retired = self.values[previous]
                if retired.snapshot is None:
                    retired.before_revert = (self.values[self.base_key], record["patches"])
            shutil.rmtree(saved,ignore_errors=True)
            return {"base":self.base_key,"previous":previous,"library":str(self.library)}

    def compile(
        self,
        id,
        source,
        exit,
        through=None,
        after=None,
        root_sha256=None,
        author_input=False,
    ):
        key = self.key(id)
        c = self.values[key]

        result = c.worker.call(
            "compile",
            key,
            source=source,
            exit=exit,
            through=through,
            after=after,
            text=bool(through),
            explain=self.profile == "development",
            root_sha256=root_sha256,
            author_input=author_input,
        )
        if self.profile != "development":
            return result
        artifact, report = result
        report["native_candidate"] = report["candidate"]
        report = dict(report, scope_candidate=key)
        cid = report["compilation_id"]
        self.observations[cid] = (report, c.description, artifact)
        if report["error"]:
            raise ValueError(f"{cid}: {report['error']}")
        if not after and artifact.startswith(b"CIMEAS1\n"):
            from compilerinfra.measured import unpack
            _, artifact = unpack(artifact)
        return artifact, cid

    async def ir_replay(self, input, exit, after, compiler="base", workload=None, output_dir=None):
        if (workload is None) != (output_dir is None):
            raise ValueError("measurement requires both workload and output_dir")
        _, cid = self.compile(compiler, Path(input).read_bytes(), exit, after=after)
        report = self.observations[cid][0]
        result = {"compilation_id": cid, "artifact_sha256": report["artifact_sha256"]}
        if workload is not None:
            result["measurement"] = await self.measure(compiler, workload, output_dir, cid)
        return result

    def verify_plugin(self, component, input, exit, compiler="base", check_boundary=None,
                      author_input=False, baseline=None):
        key = self.key(compiler)
        candidate = self.values[key]
        description = candidate.description
        components = description["components"]
        stages = description["exits"][exit]["path"]
        if component in components and components[component]["kind"] in {"contribution", "pattern"}:
            boundary = check_boundary or components[component]["at"]
            config = {"exits": {exit: {"optimizations": {component: False}}}}
        else:
            name = component.removeprefix("plugin/")
            unit = "plugin/" + name
            if not any(p["name"] == name for p in description.get("plugins", [])):
                raise ValueError(f"unknown enabled plugin or contribution: {component}")
            points = {c["at"] for c in components.values() if c["unit"] == unit}
            boundary = check_boundary or next((s for s in reversed(stages) if s in points), stages[-1])
            config = {"disabled_plugins": [*description["configuration"].get("disabled_plugins", []), name]}
        if boundary not in stages:
            raise ValueError(f"{boundary} is outside the compilation path of {exit}")
        source = Path(input).read_bytes()
        def compile_at(worker, handle, at):
            return worker.call("compare_output", handle, source=source, exit=exit,
                               through=at, author_input=author_input)

        worker = candidate.worker
        off = uuid4().hex
        worker.call("derive", off, parent=key, configuration=config)
        try:
            disabled_ir = compile_at(worker, off, boundary)
            if baseline is not None:
                base = self.key(baseline)
                if disabled_ir != compile_at(self.values[base].worker, base, boundary):
                    raise ValueError(f"disabled {component} differs from baseline at {boundary}")
            changed = disabled_ir != compile_at(worker, key, boundary)
            enabled_hash = compile_at(worker, key, None)
            disabled_hash = compile_at(worker, off, None)
            return dict(component=component, boundary=boundary, ir_changed=changed,
                        artifact_changed=enabled_hash != disabled_hash,
                        enabled_artifact_sha256=enabled_hash, disabled_artifact_sha256=disabled_hash)
        finally:
            worker.call("discard", off)

    def impact(self, id, component, compilation_id=None):
        report = None
        if compilation_id is None:
            description = self.values[self.key(id or "base")].description
        else:
            report, description, _ = self.observations[compilation_id]
            if id and self.key(id) != report["scope_candidate"]:
                raise ValueError("compilation belongs to a different candidate")

        item = description["components"][component]
        at = item["at"]
        reachable = [k for k, v in description["exits"].items() if at in v["path"]]
        owner = description["units"][item["unit"]]["owner"]
        if owner.startswith("exits/"):
            reachable = [e for e in reachable if owner == "exits/" + e]
        elif owner.startswith("levels/"):
            node = owner.split("/")[-1] + "@"
            reachable = [
                e
                for e in reachable
                if any(b.startswith(node) for b in description["exits"][e]["path"])
            ]
        events = report["events"] if report else None

        def hit(event):
            action = event["action"]
            if action == "candidate":
                detail = event["details"]
                if item["kind"] == "cost_model":
                    return detail["estimated"] and component == detail.get("model")
                return (
                    item["kind"] == "local_estimator"
                    and component in detail["estimator_versions"]
                )
            if action == "no_match" or (
                action == "contribution" and not event["changed"]
            ):
                return False
            return component in (event["implementation"], event.get("family"))

        return dict(
            reachable=reachable,
            selected=[e for e in reachable if component in description["selected"][e]],
            compilation_id=compilation_id,
            observed_exit=report["exit"] if report else None,
            root_sha256=report["root_sha256"] if report else None,
            hits=None if events is None else [event for event in events if hit(event)],
        )

    def _bench_context(self, id):
        if id != "base" or self.base_key is not None:
            c = self.values[self.key(id)]
            desc = c.description
            interpreter = c.worker.interpreter
        elif (self.workspace / "product.json").is_file():
            desc = tree(self.workspace, complete=False)
            interpreter = None
        else:
            raise ValueError(
                "open an installed product with --library or run inside a product --workspace"
            )
        bench_cfg = desc["product"].get("bench")
        if not bench_cfg or not bench_cfg.get("package"):
            raise ValueError("product declares no bench.package in product.json")
        return bench_cfg["package"], desc.get("exits", {}), interpreter

    def _call_bench_query(self, id, method: str, payload: dict):
        pkg_name, exits_map, interpreter = self._bench_context(id)
        try:
            adapter = import_module(pkg_name)
        except ModuleNotFoundError:
            if not interpreter:
                raise
            code = (
                "import importlib, json, sys; "
                "req = json.loads(sys.stdin.read()); "
                "mod = importlib.import_module(req['pkg']); "
                "out = getattr(mod, req['method'])(**req['kwargs']); "
                "print(json.dumps(out, ensure_ascii=False))"
            )
            proc = subprocess.run(
                [interpreter, "-c", code],
                input=json.dumps({"pkg": pkg_name, "method": method, "kwargs": {**payload, "exits": exits_map}}),
                text=True,
                capture_output=True,
                check=True,
            )
            return json.loads(proc.stdout)
        return getattr(adapter, method)(**payload, exits=exits_map)

    def bench_list(
        self,
        id: str = "base",
        family: str | None = None,
        exit: str | None = None,
        device_kind: str | None = None,
    ):
        return self._call_bench_query(
            id,
            "bench_list",
            {"family": family, "exit": exit, "device_kind": device_kind},
        )

    def bench_describe(self, workload: str, id: str = "base"):
        return self._call_bench_query(id, "bench_describe", {"workload": workload})

    def verify_spec(
        self,
        markdown_path: str | Path,
        exit_name: str,
        through: str,
        *,
        id: str = "base",
        fence: str = "python",
        section: str | None = None,
    ):
        key = self.key(id)
        resolved = str(Path(markdown_path).resolve(strict=True))
        return self.values[key].worker.call(
            "verify_spec",
            key,
            markdown_path=resolved,
            exit_name=exit_name,
            through=through,
            fence=fence,
            section=section,
        )

    async def measure(self, id, workload, output_dir, compilation_id=None):
        key = self.key(id)
        c = self.values[key]
        p = c.description["product"]
        adapter = p.get("bench")
        if not adapter:
            raise ValueError("product has no external Bench adapter")
        request = dict(
            candidate=key,
            library=str(c.worker.library),
            configuration=c.description["configuration"],
            python=c.worker.interpreter,
            workload=workload,
            output_dir=str(Path(output_dir).resolve()),
        )
        if compilation_id is not None:
            report, _, artifact = self.observations[compilation_id]
            if report["scope_candidate"] != key or report["error"]:
                raise ValueError(
                    "measurement needs a successful compilation of the selected candidate"
                )
            if report.get("through") or not artifact:
                raise ValueError("measurement requires a final emitted artifact")
            if not artifact.startswith(b"CIMEAS1\n"):
                from compilerinfra.measured import package_emitted
                artifact = package_emitted(report, artifact)
            from tempfile import NamedTemporaryFile
            with NamedTemporaryFile(dir=self.root, suffix=".cimeas") as package:
                package.write(artifact)
                package.flush()
                request["artifact_file"] = package.name
                result = import_module(adapter["package"]).measure(request)
                return await result if inspect.isawaitable(result) else result
        result = import_module(adapter["package"]).measure(request)
        return await result if inspect.isawaitable(result) else result

    def close(self):
        for worker in self.owned:
            worker.close()
        self.values.clear()
        self.owned.clear()
        if self.private is not None:
            self.private.cleanup()
