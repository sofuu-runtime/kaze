#!/usr/bin/env python3
"""grammar-check.py -- Phase 18 grammar drift gate.

`dist/grammars/kaze.gbnf` is the constrained-decoding and editor view of the
Kaze surface syntax.  `compiler/parser.kaze` and `compiler/ast.kaze` are the
authority.  This script extracts the parser's literal keyword vocabulary, the
unit lexicon and the core productions, compares them against the grammar, and
exits non-zero with `E_KAZE_GRAMMAR_DRIFT` when the two disagree.

The comparison is deliberately structural rather than a text diff: the grammar
may be reorganised, but every word the parser recognizes must be spellable under
the grammar, the unit words must match the unit lexicon, and the grammar's
statement/expression skeleton must cover the parser's productions.

    python3 scripts/grammar-check.py
    python3 scripts/grammar-check.py --grammar path/to/kaze.gbnf
"""
import importlib.util
import os
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_GRAMMAR = ROOT / "dist" / "grammars" / "kaze.gbnf"
PARSER = ROOT / "compiler" / "parser.kaze"
AST = ROOT / "compiler" / "ast.kaze"

# Words the grammar needs for productions whose spelling lives outside the
# parser's `is_word`/comparison literals.  Each entry names where it comes from
# so an accidental new grammar literal still fails the gate.
GRAMMAR_ONLY_WORDS = {
    "cycles": "checker.kaze deadline unit vocabulary (`@deadline(... cycles)`)",
    "us": "checker.kaze deadline unit vocabulary (`@deadline(... us)`)",
    "launch": "parser.kaze return-to-launch statement spelling",
    "or": "parser.kaze bin_prec operator keyword",
    "wcet": "parser.kaze TTA contract name in parse_routine_body",
    "and": "parser.kaze bin_prec operator keyword and between/distance join",
}

# Core grammar rules that must exist for the parser's surface.  These are the
# names constrained decoders and tooling rely on; removing one is a production
# drift even if some other rule accidentally accepts the same text.
REQUIRED_RULES = [
    "root", "line", "use-decl", "needs-decl", "tasks-decl",
    "record-decl", "routine-decl", "routine-kw", "test-decl", "when-decl",
    "every-decl", "body", "body-line", "deadline-decl", "wcet-decl",
    "stmt-line", "let-stmt", "set-stmt", "assign-stmt", "return-stmt",
    "guard-stmt", "if-stmt", "while-stmt", "for-stmt", "parallel-stmt",
    "repeat-stmt", "try-stmt", "spawn-stmt", "yield-stmt", "join-stmt",
    "cancel-stmt", "send-alert-stmt", "send-stmt", "log-stmt",
    "spawn-verb-stmt", "expression", "or-expr", "and-expr", "relational",
    "additive", "multiplicative", "unary", "postfix", "primary",
    "todo-hole", "list-literal", "args", "type", "type-arg", "unit",
    "unit-name", "per", "string",
]

# Parser statements whose grammar production names are not identical to the
# parser's own action names: map parser action -> grammar rule.
PARSER_TO_GRAMMAR_RULE = {
    "parse_program": "root",
    "parse_use_line": "use-decl",
    "parse_needs": "needs-decl",
    "parse_record": "record-decl",
    "parse_routine": "routine-decl",
    "parse_routine_body": "body",
    "parse_test": "test-decl",
    "parse_when": "when-decl",
    "parse_every": "every-decl",
    "parse_stmt": "stmt-line",
    "parse_if_chain": "if-stmt",
    "parse_else_clause": "else-arm",
    "parse_guard_exit": "exit-stmt",
    "parse_verb": "spawn-verb-stmt",
    "parse_expr": "expression",
    "parse_unary": "unary",
    "parse_postfix": "postfix",
    "parse_primary": "primary",
    "parse_list_literal": "list-literal",
    "parse_call_args": "args",
    "parse_type_ref": "type",
    "parse_type_arg": "type-arg",
    "parse_cap_list": "routine-needs",
}


def strip_comments(text):
    out = []
    i = 0
    n = len(text)
    in_string = False
    while i < n:
        c = text[i]
        if in_string:
            out.append(c)
            if c == "\\" and i + 1 < n:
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
            while i < n and text[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def load_validator():
    path = ROOT / "scripts" / "gbnf-validate.py"
    spec = importlib.util.spec_from_file_location("gbnf_validate", str(path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def grammar_vocabulary(grammar_text):
    """Return (literal_words, rule_names) from grammar text, comments removed."""
    body = strip_comments(grammar_text)
    words = set()
    for m in re.finditer(r'"([^"\\]*)"', body):
        s = m.group(1)
        if s.startswith("@"):
            s = s[1:]
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", s):
            words.add(s)
    rules = set()
    for line in body.splitlines():
        head, sep, _ = line.partition("::=")
        if sep:
            rules.add(head.strip())
    return words, rules


def parser_vocabulary(parser_text):
    """Words the parser compares against token text, with the extraction rule."""
    body = strip_comments(parser_text)
    words = set()

    # is_word(tokens, pos, "word")
    for m in re.finditer(r'is_word\([^,]+,\s*[^,]+,\s*"([A-Za-z_][A-Za-z0-9_]*)"\)', body):
        words.add(m.group(1))
    # tok_text(...) == "word" and "word" == tok_text(...)
    for m in re.finditer(r'tok_text\([^)]*\)\s*==\s*"([A-Za-z_][A-Za-z0-9_]*)"', body):
        words.add(m.group(1))
    for m in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"\s*==\s*tok_text\(', body):
        words.add(m.group(1))
    # Simple local-variable comparisons: w == "if", nw == "record", cw == "wcet",
    # pu == "seconds", per == "s2", ty == "?" ...
    for var in ("w", "nw", "cw", "noun", "pu", "per", "ty"):
        for m in re.finditer(r'\b' + var + r'\s*(?:==|!=)\s*"([A-Za-z_][A-Za-z0-9_]*)"', body):
            words.add(m.group(1))
        for m in re.finditer(r'"([A-Za-z_][A-Za-z0-9_]*)"\s*(?:==|!=)\s*' + var + r'\b', body):
            words.add(m.group(1))
    # The parser compares `tok_text(tokens, q) == "deadline"` / `"wcet"` inside a
    # parenthesised disjunction; the generic pattern above covers it, but capture
    # explicit `== "<word>"` after tok_text with the variable form too.
    for m in re.finditer(r'\(tok_text\([^)]*\)\s*==\s*"([A-Za-z_][A-Za-z0-9_]*)"\)', body):
        words.add(m.group(1))
    # bin_prec: tok_text(tokens, p) == "or"/"and" is covered; keep explicit.
    # Parser sentinel comparison `ty == "_"` is a type wildcard, not a keyword.
    words.discard("_")
    return words


def unit_vocabulary(ast_text):
    body = strip_comments(ast_text)
    m = re.search(r"action unit_word\(w\):(.*?)\n\naction is_angle_unit", body, re.S)
    if m is None:
        raise SystemExit("E_KAZE_GRAMMAR_DRIFT: could not find unit_word in compiler/ast.kaze")
    units = set(re.findall(r'"([A-Za-z]+)"', m.group(1)))
    return units


def parser_actions(parser_text):
    body = strip_comments(parser_text)
    return set(re.findall(r"^action\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(", body, re.M))


def parser_routine_keywords(parser_text):
    """Routine declaration keywords from parse_program / with_pub."""
    body = strip_comments(parser_text)
    kws = {"action", "routine", "func", "check", "filter", "fiber"}
    # Verify the source still mentions the exact set in its declaration checks.
    for kw in sorted(kws):
        if ('w == "%s"' % kw) not in body and ('nw == "%s"' % kw) not in body:
            # A future parser could restructure; do not invent drift on whitespace.
            if ('"%s"' % kw) not in body:
                raise SystemExit(
                    "E_KAZE_GRAMMAR_DRIFT: parser routine keyword '%s' is no longer present" % kw
                )
    return kws


def grammar_routine_keywords(grammar_text):
    m = re.search(r"^routine-kw\s*::=\s*(.*)$", strip_comments(grammar_text), re.M)
    if m is None:
        return set()
    return set(re.findall(r'"([A-Za-z_][A-Za-z0-9_]*)"', m.group(1)))


def main(argv):
    grammar_path = DEFAULT_GRAMMAR
    args = argv[1:]
    if "--grammar" in args:
        i = args.index("--grammar")
        if i + 1 >= len(args):
            print("grammar-check.py: --grammar needs a path", file=sys.stderr)
            return 2
        grammar_path = pathlib.Path(args[i + 1])
    if not grammar_path.is_file():
        print("E_KAZE_GRAMMAR_DRIFT: missing grammar %s" % grammar_path, file=sys.stderr)
        return 1

    grammar_text = grammar_path.read_text()
    parser_text = PARSER.read_text()
    ast_text = AST.read_text()

    validator = load_validator()
    try:
        gp = validator.GrammarParser(grammar_text)
        gp.parse()
    except validator.GrammarError as exc:
        print("E_KAZE_GRAMMAR_DRIFT: malformed grammar: %s" % exc, file=sys.stderr)
        return 1

    grammar_words, grammar_rules = grammar_vocabulary(grammar_text)
    parser_words = parser_vocabulary(parser_text)
    units = unit_vocabulary(ast_text)
    actions = parser_actions(parser_text)

    errors = []

    # 1. Every parser keyword must be a grammar literal (possibly a unit word
    #    captured by the `unit-name` production).
    for w in sorted(parser_words - grammar_words - units):
        errors.append("parser keyword '%s' is not a literal in %s" % (w, grammar_path.name))

    # 2. Every unit word recognized by ast.kaze must be in unit-name, and the
    #    grammar must not invent a unit the checker/parser do not know.
    for u in sorted(units - grammar_words):
        errors.append("unit word '%s' from compiler/ast.kaze is missing from the grammar" % u)
    for w in sorted(grammar_words - parser_words - units - set(GRAMMAR_ONLY_WORDS)):
        errors.append("grammar literal '%s' is not recognized by parser.kaze or the unit lexicon" % w)

    # 3. Required production skeleton.
    for rule in REQUIRED_RULES:
        if rule not in grammar_rules:
            errors.append("grammar is missing required rule '%s'" % rule)

    # 4. Parser surfaces that lower to named productions must have a grammar home.
    for action, rule in sorted(PARSER_TO_GRAMMAR_RULE.items()):
        if action in actions and rule not in grammar_rules:
            errors.append("parser production %s expects grammar rule '%s'" % (action, rule))

    # 5. Routine keywords must agree exactly.
    pkw = parser_routine_keywords(parser_text)
    gkw = grammar_routine_keywords(grammar_text)
    if pkw != gkw:
        errors.append(
            "routine keywords differ: parser=%s grammar=%s"
            % (sorted(pkw), sorted(gkw))
        )

    # 6. Deadline / wcet contract vocabulary must be accepted by the grammar.
    for word in ("deadline", "wcet", "cycles", "us", "ms"):
        if word not in grammar_words:
            errors.append("TTA contract vocabulary '%s' is missing from the grammar" % word)

    if errors:
        for e in errors:
            print("E_KAZE_GRAMMAR_DRIFT: %s" % e, file=sys.stderr)
        print(
            "grammar-check.py: E_KAZE_GRAMMAR_DRIFT (%d divergence(s) between parser and %s)"
            % (len(errors), grammar_path),
            file=sys.stderr,
        )
        return 1

    print(
        "grammar-check.py: parser and %s agree (%d parser words, %d grammar literals, %d unit words, %d rules)"
        % (grammar_path.name, len(parser_words), len(grammar_words), len(units), len(grammar_rules))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
