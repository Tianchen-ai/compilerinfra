"""Canonical action catalog used by every host."""

import base64
import difflib
from pathlib import Path
from typing import Any
from . import inspection, scaffold, workspace
from .plugins import Actions


class Catalog:
    def __init__(self, scope):
        self.scope = scope
        self.builtins = Actions(None)

        def action(name, fn):
            self.builtins.action(fn)
            self.builtins.actions[name] = self.builtins.actions.pop(fn.__name__)

        def layout(compiler: str = "base"):
            """Describe the linked tree, native owners, source locations and actual configuration."""
            return scope.values[scope.key(compiler)].description

        def components(
            compiler: str = "base",
            unit: str | None = None,
            kind: str | None = None,
            exit: str | None = None,
            boundary: str | None = None,
            operation: str | None = None,
        ):
            """List registered components by unit, kind, exit, boundary, or root op."""
            return inspection.query_components(
                scope, compiler=compiler, unit=unit, kind=kind, exit_filter=exit,
                boundary=boundary, operation=operation,
            )

        def inspect_compiler(
            compiler: str = "base",
            compilation_id: str | None = None,
        ):
            """Inspect the installed compiler layout, source locations, plugins, and optional compilation permissions."""
            description = layout(compiler)
            out = dict(
                description,
                native_plugins=description.get("plugins", []),
                source_locations=scope.source_locations(compiler),
                **self.plugins(compiler),
            )
            if compilation_id is not None:
                obs = scope.observations[compilation_id]
                report = obs[0] if isinstance(obs, tuple) else obs
                out["numerical_permissions"] = report.get("numerical_permissions")
            return out

        def compile_ir(
            input: str,
            exit: str,
            compiler: str = "base",
            through: str | None = None,
            after: str | None = None,
            output: str | None = None,
            author_input: bool = False,
            root_sha256: str | None = None,
        ):
            """Compile root IR or resume bytecode at a named boundary."""
            artifact, cid = scope.compile(
                compiler,
                Path(input).read_bytes(),
                exit,
                through,
                after,
                author_input=author_input,
                root_sha256=root_sha256,
            )
            if output:
                Path(output).write_bytes(artifact)
                return {"compilation_id": cid, "output": output, "bytes": len(artifact)}
            return {
                "compilation_id": cid,
                "base64": base64.b64encode(artifact).decode(),
            }

        action("layout", layout)
        action("components", components)
        action("inspect", inspect_compiler)
        def doctor(compiler: str = "base"):
            """Probe this installed compiler's optional target dependencies."""
            key = scope.key(compiler)
            return scope.values[key].worker.call("doctor", key)

        def bench_list(
            compiler: str = "base",
            family: str | None = None,
            exit: str | None = None,
            device_kind: str | None = None,
        ):
            """List Bench workloads joined with this product's declared exits and device kinds."""
            return scope.bench_list(
                compiler, family=family, exit=exit, device_kind=device_kind
            )

        def bench_describe(workload: str, compiler: str = "base"):
            """Describe a Bench workload's source file:line, reachable exits, devices, and references."""
            return scope.bench_describe(workload, compiler)

        def workspace_gc_action(
            root: str | None = None,
            target: str = "main",
            exclude: list[str] | None = None,
            dry_run: bool = False,
        ):
            """Remove clean linked git worktrees whose branches are already merged."""
            return workspace.workspace_gc(
                root or scope.workspace,
                target=target,
                exclude=exclude or (),
                dry_run=dry_run,
            )

        def verify_spec(
            markdown_path: str,
            exit_name: str,
            through: str,
            fence: str = "python",
            section: str | None = None,
            compiler: str = "base",
        ):
            """Verify fenced code blocks in a Markdown design spec against a native compiler boundary."""
            return scope.verify_spec(
                markdown_path,
                exit_name,
                through,
                id=compiler,
                fence=fence,
                section=section,
            )

        action("doctor", doctor)
        action("bench-list", bench_list)
        action("bench-describe", bench_describe)
        action("workspace-gc", workspace_gc_action)
        action("verify-spec", verify_spec)
        action("compile", compile_ir)
        if scope.profile == "runtime":
            return

        async def ir_replay(input: str, exit: str, after: str, compiler: str = "base",
                            workload: Any = None, output_dir: str | None = None):
            """Replay edited MLIR and optionally measure its emitted artifact in Bench."""
            return await scope.ir_replay(input, exit, after, compiler, workload, output_dir)

        def verify_plugin(component: str, input: str, exit: str, compiler: str = "base",
                          check_boundary: str | None = None, author_input: bool = False,
                          baseline: str | None = None):
            """Compare enabled and disabled IR and artifacts without running a workload."""
            return scope.verify_plugin(component, input, exit, compiler, check_boundary,
                                       author_input, baseline)

        action("ir-replay", ir_replay)
        action("verify-plugin", verify_plugin)

        def derive(
            configuration: dict | None = None,
            patch: str = "",
            compiler: str = "base",
            extension_patches: dict[str, str] | None = None,
        ):
            """Derive a compiler configuration or build an independent patched source candidate."""
            return scope.derive(compiler, configuration or {}, patch, extension_patches)

        def explain(compilation_id: str):
            """Read the transformation events for this compilation."""
            return scope.observations[compilation_id][0]

        def compare(
            input: str, exit: str, through: str, compiler: str, baseline: str = "base"
        ):
            """Compare two candidates at the same representation boundary."""

            def contract(id):
                desc = layout(id)
                owner = through.partition("@")[0]
                if owner in desc["nodes"]:
                    return ("node", desc["nodes"][owner]["contract"])
                return (
                    "exit",
                    desc["exits"][owner]["at"],
                    desc["exits"][owner]["description"],
                )

            if contract(compiler) != contract(baseline):
                raise ValueError(f"different representation contracts at {through}")
            data = Path(input).read_bytes()
            results = [
                scope.compile(id, data, exit, through) for id in (baseline, compiler)
            ]
            a, b = [
                artifact.decode().splitlines(keepends=True) for artifact, _ in results
            ]
            return {
                "compilation_ids": [cid for _, cid in results],
                "changed": a != b,
                "diff": "".join(difflib.unified_diff(a, b, baseline, compiler)),
            }

        def impact(
            component: str,
            compiler: str | None = None,
            compilation_id: str | None = None,
        ):
            """Inspect reachability, configuration selection and hits for a compilation ID."""
            return scope.impact(compiler, component, compilation_id)

        def read_skill(name: str, compiler: str = "base"):
            """Read a framework or installed product skill."""
            if name in {"compiler-development", "performance-iteration"}:
                return (Path(__file__).parent / "skills" / (name + ".md")).read_text()
            key = scope.key(compiler)
            return scope.values[key].worker.call("skill", key, name=name)

        def model_accuracy(records: str, k: int = 1):
            """Evaluate cost-model latency prediction error and ranking against Bench measurements, separated by data split."""
            import json
            from compilerinfra.performance import accuracy

            return accuracy(json.loads(Path(records).read_text()), k)

        async def measure(
            workload: Any,
            output_dir: str,
            compiler: str = "base",
            compilation_id: str | None = None,
        ):
            """Hand this installed candidate and the opaque workload to the product's Bench."""
            return await scope.measure(compiler, workload, output_dir, compilation_id)

        def adopt(compiler: str):
            """Apply the candidate to the product sources, rebuild and reinstall the baseline."""
            return scope.adopt(compiler)

        def discard(compiler: str):
            """Release one candidate handle and any build it alone owns."""
            return scope.discard(compiler)

        def revert():
            """Restore the sources and installation that preceded the latest adoption."""
            return scope.revert()

        for fn in [
            derive,
            explain,
            compare,
            impact,
            read_skill,
            model_accuracy,
            measure,
            adopt,
            revert,
            discard,
            scaffold.init,
            scaffold.add_level,
            scaffold.add_node,
            scaffold.add_exit,
            scaffold.add_runtime,
            scaffold.host_config,
        ]:
            action(fn.__name__.replace("_", "-"), fn)

    def plugins(self, id):
        key = self.scope.key(id)
        catalog = self.scope.values[key].worker.call("catalog", key)
        if self.scope.profile == "development":
            catalog["skills"].extend(("compiler-development", "performance-iteration"))
        return catalog

    def schemas(self):
        result = self.builtins.describe()["actions"]
        variants = {}
        for key in self.scope.values:
            for name, entry in self.plugins(key)["actions"].items():
                if name in self.builtins.actions:
                    raise ValueError(
                        f"installed action collides with SDK action {name}"
                    )
                schema = entry["parameters"]
                if "compiler" in schema["properties"]:
                    raise ValueError(
                        f"{name}: compiler is reserved for candidate selection"
                    )
                selection = {"type": "string", "enum": [key]}
                if key == self.scope.base_key:
                    selection["enum"].append("base")
                    selection["default"] = "base"
                else:
                    schema.setdefault("required", []).append("compiler")
                schema["properties"]["compiler"] = selection
                variants.setdefault(name, []).append(entry)
        for name, entries in variants.items():
            result[name] = (
                entries[0]
                if len(entries) == 1
                else {
                    "description": entries[0]["description"],
                    "parameters": {
                        "type": "object",
                        "oneOf": [e["parameters"] for e in entries],
                    },
                }
            )
        return result

    async def invoke(self, name, args):
        if name == "actions":
            return self.schemas()
        if name in self.builtins.actions:
            return await self.builtins.invoke(name, args)
        args = dict(args)
        key = self.scope.key(args.pop("compiler", "base"))
        return self.scope.values[key].worker.call(
            "action", key, name=name, arguments=args
        )
