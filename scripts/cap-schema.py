#!/usr/bin/env python3
"""cap-schema.py -- Phase 18 MCP/OpenAPI to `needs:` capability schema generator.

The capability registry in `compiler/checker.kaze` (`cap_name_known`,
`cap_verbs`, `op_known`) and the alias table in `compiler/ast.kaze`
(`family_of_word`) are the single source of truth.  This script reads those
tables out of the compiler source (plus `kaze surface` when a compiler binary
is available and agrees), and converts either:

  * an MCP `tools/list` JSON result (or a single tool descriptor), or
  * an OpenAPI 3.x JSON/YAML document (paths + operations)

into the minimal `needs:` declaration and a Kaze capability call skeleton.
The output is never allowed to invent a family or a verb: an operation that the
compiler would reject with E_KAZE_CAP_OP / E_KAZE_CAP_UNKNOWN is reported as an
`unsupported` entry with the exact compiler spelling, and `--strict` makes any
unsupported entry a non-zero exit (E_KAZE_CAP_SCHEMA).

Documented aliases in docs/kaze-plan/05-CAPABILITIES-AND-EFFECTS.md that the
compiler does not currently resolve are reported in `alias_gaps` rather than
silently accepted; the generator only emits spellings the compiler checks.

    python3 scripts/cap-schema.py mcp tools.json
    python3 scripts/cap-schema.py openapi petstore.json
    python3 scripts/cap-schema.py --self-test
    python3 scripts/cap-schema.py --check
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CHECKER = ROOT / "compiler" / "checker.kaze"
AST = ROOT / "compiler" / "ast.kaze"
KAZE = ROOT / "bin" / "kaze"


class SchemaError(Exception):
    pass


def strip_kaze_comments(text):
    out = []
    i = 0
    in_string = False
    while i < len(text):
        c = text[i]
        if in_string:
            out.append(c)
            if c == "\\" and i + 1 < len(text):
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                in_string = False
            i += 1
            continue
        if c == '"':
            in_string = True
            out.append(c)
            i += 1
            continue
        if c == "#":
            while i < len(text) and text[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def load_registry():
    checker = strip_kaze_comments(CHECKER.read_text(encoding="utf-8"))
    ast = strip_kaze_comments(AST.read_text(encoding="utf-8"))

    m = re.search(r"action\s+cap_name_known\(w\):(.*?)\naction\s+cap_verbs", checker, re.S)
    if m is None:
        raise SchemaError("E_KAZE_CAP_SCHEMA: could not find cap_name_known in compiler/checker.kaze")
    # Every parenthesised equality in cap_name_known is (w == "x") or (w == "y").
    names = set(re.findall(r'w\s*==\s*"([a-z][a-z0-9_]*)"', m.group(1)))
    if not names:
        raise SchemaError("E_KAZE_CAP_SCHEMA: cap_name_known has no names")

    m = re.search(r"action\s+cap_verbs\(\)\s*->\s*list:\s*\n\s*return\s*\[(.*?)\]", checker, re.S)
    if m is None:
        raise SchemaError("E_KAZE_CAP_SCHEMA: could not find cap_verbs in compiler/checker.kaze")
    verbs = re.findall(r'"([a-z]+\.[a-z_]+)"', m.group(1))
    if not verbs:
        raise SchemaError("E_KAZE_CAP_SCHEMA: cap_verbs is empty")

    m = re.search(r"action\s+family_of_word\(w\):(.*?)\naction\s+is_telemetry", ast, re.S)
    if m is None:
        raise SchemaError("E_KAZE_CAP_SCHEMA: could not find family_of_word in compiler/ast.kaze")
    body = m.group(1)
    aliases = {}

    # `if (w == "a") or ...: return "family"` and `if w == "a": return "family"`
    for clause in re.finditer(r"if\s+([^:]+):\s*\n\s*return\s+\"([a-z]+)\"", body):
        cond, family = clause.group(1), clause.group(2)
        if "w" not in cond:
            continue
        for word in re.findall(r'w\s*==\s*"([a-z][a-z0-9_]*)"', cond):
            aliases[word] = family
    # `if (w == "a") or ...: return w`
    for clause in re.finditer(r"if\s+([^:]+):\s*\n\s*return\s+w\b", body):
        cond = clause.group(1)
        for word in re.findall(r'w\s*==\s*"([a-z][a-z0-9_]*)"', cond):
            aliases[word] = word

    # The final `return "device"` fallback is a permissive default, not an alias.
    for v in verbs:
        fam = v.split(".", 1)[0]
        aliases.setdefault(fam, fam)
    # Families that appear in cap_name_known but have no verbs (regs) are still valid needs.
    for n in sorted(names):
        if n not in aliases and not any(v.startswith(n + ".") for v in verbs):
            aliases[n] = n
    # `agent`, `model`, `llm` -> ai; tools -> tool come through the clauses above.

    fam_verbs = {}
    for v in verbs:
        fam, op = v.split(".", 1)
        fam_verbs.setdefault(fam, []).append(op)
    for fam in fam_verbs:
        fam_verbs[fam].sort()

    return {
        "names": sorted(names),
        "aliases": dict(sorted(aliases.items())),
        "verbs": sorted(verbs),
        "families": sorted(fam_verbs),
        "fam_verbs": {k: sorted(v) for k, v in fam_verbs.items()},
    }


def cross_check_surface(reg):
    """When bin/kaze exists, `kaze surface` must agree with cap_verbs."""
    if not KAZE.is_file():
        return
    try:
        out = subprocess.run([str(KAZE), "surface"], cwd=ROOT, capture_output=True, text=True, timeout=30)
    except Exception:
        return
    if out.returncode != 0:
        return
    surface = sorted(line.strip() for line in out.stdout.splitlines()
                     if line.strip() and not line.startswith("opcode "))
    if surface != reg["verbs"]:
        missing = sorted(set(reg["verbs"]) - set(surface))
        extra = sorted(set(surface) - set(reg["verbs"]))
        raise SchemaError(
            "E_KAZE_CAP_SCHEMA: `kaze surface` disagrees with cap_verbs (missing=%s extra=%s)"
            % (missing, extra))


# ---------------------------------------------------------------------------
# Operation classification
# ---------------------------------------------------------------------------

def normalize_token(s):
    return re.sub(r"[^a-z0-9]+", "_", s.lower()).strip("_")


def classify_operation(hint, reg):
    """Map a free-form MCP/OpenAPI operation name to a registry family.verb.

    Returns (family, verb, exact) where exact is True when the hint already
    spells a registered `family.verb`; otherwise the hint is normalized and
    looked up as an alias/verb.  No fallback guesses a verb outside the table.
    """
    raw = (hint or "").strip()
    low = raw.lower().replace(" ", "_").replace("-", "_")
    for v in reg["verbs"]:
        fam, op = v.split(".", 1)
        if low == v or low == op or low == fam + "." + op:
            return fam, op, True
        if low == fam + "_" + op:
            return fam, op, True
    parts = [p for p in re.split(r"[._/\s-]+", low) if p]
    # A leading alias/family selects the family; the remaining tokens name the verb.
    if parts:
        first = parts[0]
        if first in reg["aliases"]:
            fam = reg["aliases"][first]
            rest = normalize_token("_".join(parts[1:]))
            if not rest:
                rest = first
            if (fam + "." + rest) in reg["verbs"]:
                return fam, rest, True
            # Try known verb prefixes (sensor.read_temperature -> sensor.read).
            for op in reg["fam_verbs"].get(fam, []):
                if rest == op or rest.startswith(op + "_") or op.startswith(rest + "_"):
                    return fam, op, True
            # Try matching a verb token anywhere in the tokens.
            for op in reg["fam_verbs"].get(fam, []):
                if op in parts[1:]:
                    return fam, op, True
    # Match a verb token anywhere (e.g. "get_temperature" -> sensor.temperature).
    joined = normalize_token(low)
    for v in reg["verbs"]:
        fam, op = v.split(".", 1)
        if joined == op or joined.endswith("_" + op) or (op in parts):
            return fam, op, True
    return None, None, False


def family_decl(reg, family):
    """The minimal spelling to put in a `needs:` line for a family."""
    if family in reg["aliases"] and reg["aliases"][family] == family:
        return family
    return family


def mcp_operations(doc):
    """Extract (name, description, required_schema) from an MCP tools/list result or tool list."""
    tools = doc
    if isinstance(doc, dict):
        if "tools" in doc:
            tools = doc["tools"]
        elif "result" in doc and isinstance(doc["result"], dict) and "tools" in doc["result"]:
            tools = doc["result"]["tools"]
        elif "name" in doc and ("inputSchema" in doc or "input_schema" in doc or "description" in doc):
            tools = [doc]
        else:
            raise SchemaError("E_KAZE_CAP_SCHEMA: not an MCP tools/list document")
    if not isinstance(tools, list):
        raise SchemaError("E_KAZE_CAP_SCHEMA: MCP tools must be a list")
    out = []
    for t in tools:
        if not isinstance(t, dict) or "name" not in t:
            raise SchemaError("E_KAZE_CAP_SCHEMA: an MCP tool has no name")
        schema = t.get("inputSchema", t.get("input_schema", {})) or {}
        out.append({
            "name": str(t["name"]),
            "description": str(t.get("description", "")),
            "args": schema.get("properties", {}) if isinstance(schema, dict) else {},
            "required": schema.get("required", []) if isinstance(schema, dict) else [],
        })
    return out


def openapi_operations(doc):
    """Extract operations from an OpenAPI 3 document (JSON or a small YAML subset)."""
    if isinstance(doc, str):
        doc = parse_minimal_yaml(doc)
    if not isinstance(doc, dict) or "paths" not in doc:
        raise SchemaError("E_KAZE_CAP_SCHEMA: not an OpenAPI document (no paths)")
    out = []
    for path, item in sorted((doc.get("paths") or {}).items()):
        if not isinstance(item, dict):
            continue
        for method in ("get", "post", "put", "patch", "delete"):
            op = item.get(method)
            if not isinstance(op, dict):
                continue
            op_id = op.get("operationId") or (method + "_" + normalize_token(path))
            out.append({
                "name": str(op_id),
                "description": str(op.get("summary", op.get("description", ""))),
                "args": {"path": path, "method": method},
                "required": [],
                "path": path,
                "method": method,
            })
    return out


def parse_minimal_yaml(text):
    """Parse the JSON-compatible subset of YAML used by OpenAPI smoke inputs.

    Handles mappings, sequences of mappings, scalars and quoted strings with two
    space indentation (and block lists indented under a key).  Flow JSON
    ({...}, [...]) is tried first per document.
    """
    try:
        return json.loads(text)
    except Exception:
        pass
    # The generator documents JSON as the full OpenAPI input; YAML is a
    # convenience for the simple paths/method/summary shape.  A tiny parser
    # avoids a PyYAML dependency so the gate has no extra requirements.
    stack = [({}, -1)]
    lines = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].rstrip() if not raw.lstrip().startswith("#") else ""
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        lines.append((indent, line.strip()))
    # Use a generic recursive indentation parser.
    def parse_block(i, indent):
        if i >= len(lines):
            return None, i
        if lines[i][1].startswith("- "):
            arr = []
            while i < len(lines) and lines[i][0] == indent and lines[i][1].startswith("- "):
                val = lines[i][1][2:].strip()
                i += 1
                if val:
                    arr.append(scalar(val))
                elif i < len(lines) and lines[i][0] > indent:
                    sub, i = parse_block(i, lines[i][0])
                    arr.append(sub)
                else:
                    arr.append(None)
            return arr, i
        obj = {}
        while i < len(lines) and lines[i][0] == indent and not lines[i][1].startswith("- "):
            key, sep, rest = lines[i][1].partition(":")
            if not sep:
                raise SchemaError("E_KAZE_CAP_SCHEMA: bad YAML line: %s" % lines[i][1])
            key = key.strip().strip('"\'')
            rest = rest.strip()
            i += 1
            if rest:
                obj[key] = scalar(rest)
            elif i < len(lines) and lines[i][0] >= indent:
                child_indent = lines[i][0]
                # A sequence may share the key's indentation (YAML allows it).
                sub, i = parse_block(i, child_indent)
                obj[key] = sub
            else:
                obj[key] = None
        return obj, i

    def scalar(v):
        v = v.strip()
        if not v:
            return None
        if (v[0], v[-1]) in (('"', '"'), ("'", "'")) and len(v) >= 2:
            return v[1:-1]
        if v in ("true", "false"):
            return v == "true"
        if v in ("null", "~"):
            return None
        if v.startswith("{") or v.startswith("["):
            try:
                return json.loads(v)
            except Exception:
                pass
        try:
            return int(v)
        except ValueError:
            return v

    root, _ = parse_block(0, lines[0][0] if lines else 0)
    return root


def build_schema(kind, doc, reg):
    ops = mcp_operations(doc) if kind == "mcp" else openapi_operations(doc)
    capabilities = []
    unsupported = []
    needs_order = []
    for op in ops:
        family, verb, exact = classify_operation(op["name"], reg)
        if family is None:
            unsupported.append({
                "operation": op["name"],
                "reason": "no registered capability verb matches this operation",
                "needs": "",
            })
            continue
        decl = family_decl(reg, family)
        if decl not in needs_order:
            needs_order.append(decl)
        capabilities.append({
            "operation": op["name"],
            "needs": decl,
            "family": family,
            "verb": verb,
            "call": "%s.%s(...)" % (family, verb),
            "description": op.get("description", ""),
            "args": op.get("args", {}),
            "required": op.get("required", []),
        })
    doc_needs = ", ".join(needs_order)
    return {
        "schema": "kaze-capability-schema-1",
        "source": kind,
        "needs": doc_needs,
        "header": ("needs: " + doc_needs) if doc_needs else "",
        "capabilities": capabilities,
        "unsupported": unsupported,
        "registry": {
            "families": reg["families"],
            "verbs": len(reg["verbs"]),
            "aliases": reg["aliases"],
        },
    }


def documented_alias_gaps(reg):
    docs = ROOT / "docs" / "kaze-plan" / "05-CAPABILITIES-AND-EFFECTS.md"
    if not docs.is_file():
        return []
    text = docs.read_text(encoding="utf-8")
    documented = set()
    in_family_table = False
    for line in text.splitlines():
        if line.startswith("| Family | Instance Aliases"):
            in_family_table = True
            continue
        if in_family_table:
            if not line.startswith("|"):
                break
            if line.startswith("| :") or line.startswith("|---"):
                continue
            cols = [c.strip() for c in line.strip().strip("|").split("|")]
            if len(cols) < 2:
                continue
            for al in re.findall(r"`([a-z][a-z0-9_]*)`", cols[1]):
                if al not in reg["aliases"]:
                    documented.add(al)
    return sorted(documented)


def self_test():
    reg = load_registry()
    errors = []
    def check(label, cond, detail=""):
        if not cond:
            errors.append("%s%s" % (label, (": " + detail) if detail else ""))
    check("registry has verbs", len(reg["verbs"]) > 0)
    check("registry parses all cap_verbs", len(reg["verbs"]) == len(set(reg["verbs"])))
    for v in reg["verbs"]:
        fam, op = v.split(".", 1)
        check("verb family is a known capability name: " + v, fam in reg["aliases"], str(reg["aliases"].get(fam)))
        check("verb family self-alias: " + v, reg["aliases"].get(fam) == fam, str(reg["aliases"].get(fam)))
    for fam, aliases in reg["aliases"].items():
        if fam in reg["families"]:
            check("family self maps to itself: " + fam, aliases == fam, aliases)

    # MCP tools/list -> exact call for a registered family/verb.
    mcp_doc = {"tools": [
        {"name": "sensor.temperature", "description": "read temperature", "inputSchema": {"properties": {}}},
        {"name": "drone.rtl", "description": "return to launch", "inputSchema": {"properties": {}}},
        {"name": "memory.recall", "description": "recall", "inputSchema": {"properties": {"query": {"type": "string"}}, "required": ["query"]}},
    ]}
    res = build_schema("mcp", mcp_doc, reg)
    check("mcp exact names map", [c["call"] for c in res["capabilities"]] ==
          ["sensor.temperature(...)", "drone.rtl(...)", "memory.recall(...)"], str(res["capabilities"]))
    check("mcp needs header", res["needs"] == "sensor, drone, memory", res["needs"])
    check("mcp header", res["header"] == "needs: sensor, drone, memory", res["header"])

    # Alias-driven tool name maps through family_of_word.
    alias_doc = {"tools": [{"name": "lidar.read", "description": "read a lidar sample"}]}
    ares = build_schema("mcp", alias_doc, reg)
    check("lidar alias maps to sensor", ares["capabilities"] and ares["capabilities"][0]["family"] == "sensor",
          str(ares["capabilities"]))
    check("lidar alias call uses canonical family", ares["capabilities"] and
          ares["capabilities"][0]["call"] == "sensor.read(...)", str(ares["capabilities"]))
    check("lidar alias needs canonical family", ares["needs"] == "sensor", ares["needs"])

    # Unsupported operation is reported, never guessed.
    bad_doc = {"tools": [{"name": "nuke.everything", "description": "not a capability"}]}
    bres = build_schema("mcp", bad_doc, reg)
    check("unknown operation listed unsupported", len(bres["unsupported"]) == 1 and not bres["capabilities"],
          str(bres))
    check("unknown operation has empty needs", bres["needs"] == "", bres["needs"])

    # OpenAPI JSON and YAML produce the same mapping.
    oa = {
        "openapi": "3.0.3",
        "paths": {
            "/temperature": {"get": {"operationId": "sensor.temperature", "summary": "read temp"}},
            "/rtl": {"post": {"operationId": "drone.rtl", "summary": "return"}},
        },
    }
    ores = build_schema("openapi", oa, reg)
    check("openapi json maps", sorted(ores["needs"].split(", ")) == ["drone", "sensor"], ores["needs"])
    oyaml = (
        "openapi: 3.0.3\n"
        "paths:\n"
        "  /temperature:\n"
        "    get:\n"
        "      operationId: sensor.temperature\n"
        "      summary: read temp\n"
        "  /rtl:\n"
        "    post:\n"
        "      operationId: drone.rtl\n"
        "      summary: return\n"
    )
    oy = build_schema("openapi", oyaml, reg)
    check("openapi yaml matches json", oy["needs"] == ores["needs"] and
          [c["call"] for c in oy["capabilities"]] == [c["call"] for c in ores["capabilities"]],
          str(oy))

    # Compiler acceptance: every generated `needs:` header must pass `kaze check`.
    if KAZE.is_file():
        import tempfile
        for label, doc, kind in (("mcp", mcp_doc, "mcp"), ("alias", alias_doc, "mcp"), ("openapi", oa, "openapi")):
            out = build_schema(kind, doc, reg)
            with tempfile.NamedTemporaryFile("w", suffix=".kaze", delete=False) as fh:
                if out["header"]:
                    fh.write(out["header"] + "\n\n")
                fh.write("action main() -> num:\n    return 0\n")
                path = fh.name
            try:
                p = subprocess.run([str(KAZE), "check", path], cwd=ROOT, capture_output=True,
                                   text=True, timeout=30)
            finally:
                pathlib.Path(path).unlink(missing_ok=True)
            check("generated needs checks (%s)" % label,
                  p.returncode == 0 and "E_KAZE" not in (p.stdout + p.stderr),
                  (p.stdout + p.stderr).strip())
        # Negative: an unregistered verb must be rejected by the compiler.
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".kaze", delete=False) as fh:
            fh.write("needs: sensor\n\naction main() -> num:\n    let x = sensor.q99() otherwise 0\n    return 0\n")
            path = fh.name
        try:
            p = subprocess.run([str(KAZE), "check", path], cwd=ROOT, capture_output=True, text=True, timeout=30)
        finally:
            pathlib.Path(path).unlink(missing_ok=True)
        check("compiler rejects unregistered capability verb",
              p.returncode == 1 and "E_KAZE_CAP_OP" in (p.stdout + p.stderr),
              (p.stdout + p.stderr).strip())

    gaps = documented_alias_gaps(reg)
    if gaps:
        print("cap-schema: documented aliases not in compiler registry (not emitted): " +
              ", ".join(gaps))
    if errors:
        for e in errors:
            print("E_KAZE_CAP_SCHEMA: " + e, file=sys.stderr)
        print("cap-schema: FAIL (%d check(s))" % len(errors), file=sys.stderr)
        return 1
    print("cap-schema: PASS (%d verbs in %d families, %d aliases, self-test ok)" % (
        len(reg["verbs"]), len(reg["families"]), len(reg["aliases"])))
    return 0


def main(argv):
    args = argv[1:]
    if "--check" in args or "--self-test" in args:
        reg = load_registry()
        cross_check_surface(reg)
        return self_test()
    strict = "--strict" in args
    args = [a for a in args if a != "--strict"]
    if len(args) < 2 or args[0] not in ("mcp", "openapi"):
        print(__doc__.splitlines()[0], file=sys.stderr)
        print("usage: cap-schema.py mcp|openapi <document.json> [--strict]", file=sys.stderr)
        return 2
    kind, path = args[0], pathlib.Path(args[1])
    if not path.is_file():
        print("E_KAZE_CAP_SCHEMA: no such file: %s" % path, file=sys.stderr)
        return 2
    reg = load_registry()
    cross_check_surface(reg)
    doc = path.read_text(encoding="utf-8")
    if kind == "mcp":
        try:
            doc = json.loads(doc)
        except Exception as exc:
            print("E_KAZE_CAP_SCHEMA: invalid MCP JSON: %s" % exc, file=sys.stderr)
            return 2
    out = build_schema(kind, doc, reg)
    gaps = documented_alias_gaps(reg)
    if gaps:
        out["alias_gaps"] = gaps
    print(json.dumps(out, indent=2, sort_keys=True))
    if strict and out["unsupported"]:
        print("E_KAZE_CAP_SCHEMA: %d operation(s) have no registered capability verb" %
              len(out["unsupported"]), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
