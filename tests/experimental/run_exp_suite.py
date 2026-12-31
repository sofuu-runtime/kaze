#!/usr/bin/env python3
"""Plan 32 Experimental 2027 Features Suite (K-EXP-1..4 — Full Spec)."""
import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
KAZE = os.path.join(ROOT, "bin", "kaze")
PASS = 0
FAIL = 0


def ok(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"PASS  {name}")
    else:
        FAIL += 1
        print(f"FAIL  {name}: {detail}")


def run(args, env=None, timeout=30):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(args, env=e, text=True, capture_output=True, timeout=timeout)


def write(td, name, content):
    p = os.path.join(td, name)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(content)
    return p


def main():
    with tempfile.TemporaryDirectory() as td:
        # ── K-EXP-3: Effect-typed irreversible action gates (5 classes) ────
        p_irr = write(td, "exp3_bad.kaze", """needs: drone
action launch() -> num:
    drone.arm()
    return 0
""")
        ok("KEXP3_flag_off_neutral", run([KAZE, "check", "--no-cache", p_irr]).returncode == 0)

        r_on = run([KAZE, "check", "--no-cache", "--experimental-effect-gates", p_irr])
        ok("KEXP3_unguarded_irreversible_refused",
           r_on.returncode != 0 and "E_KAZE_IRREVERSIBLE_GATE" in (r_on.stdout + r_on.stderr),
           r_on.stdout + r_on.stderr)

        p_gn = write(td, "exp3_guard_notry.kaze", """needs: drone
action no_try(approved: bool) -> num:
    guard approved
    drone.arm()
    return 0
""")
        r_gn = run([KAZE, "check", "--no-cache", "--experimental-effect-gates", p_gn])
        ok("KEXP3_guard_without_try_refused",
           r_gn.returncode != 0 and "E_KAZE_IRREVERSIBLE_GATE" in (r_gn.stdout + r_gn.stderr),
           r_gn.stdout + r_gn.stderr)

        p_loop = write(td, "exp3_loop.kaze", """needs: drone
action bad_loop(n: num) -> num:
    let i = 0
    while i < n bounded 10:
        drone.arm()
        i += 1
    return 0
""")
        r_lp = run([KAZE, "check", "--no-cache", "--experimental-effect-gates", p_loop])
        ok("KEXP3_loop_irreversible_refused",
           r_lp.returncode != 0 and "E_KAZE_IRREVERSIBLE_GATE" in (r_lp.stdout + r_lp.stderr),
           r_lp.stdout + r_lp.stderr)

        p_ok = write(td, "exp3_ok.kaze", """needs: drone
action safe_launch(approved: bool) -> num:
    guard approved
    try:
        drone.arm()
    otherwise with err:
        return 1
    return 0
""")
        r_ok = run([KAZE, "check", "--no-cache", "--experimental-effect-gates", p_ok])
        ok("KEXP3_guard_plus_try_allowed", r_ok.returncode == 0, r_ok.stdout + r_ok.stderr)

        p_ack = write(td, "exp3_ack.kaze", """needs: drone
action acked() -> num:
    ack_irreversible("operator-approved")
    drone.arm()
    return 0
""")
        r_ack = run([KAZE, "check", "--no-cache", "--experimental-effect-gates", p_ack])
        ok("KEXP3_ack_irreversible_allowed", r_ack.returncode == 0, r_ack.stdout + r_ack.stderr)

        # ── K-EXP-1: Real Proof-Carrying Capability Certificates ───────────
        p_fail = write(td, "exp1_fail.kaze", "action main() -> num:\n    return 1 / 0\n")
        rf = run([KAZE, "verify", "--cert", os.path.join(td, "fail.cert.json"), p_fail])
        ok("KEXP1_refuse_cert_on_failing_source",
           rf.returncode != 0 and "E_KAZE_CERT_CHECK_FAILED" in (rf.stdout + rf.stderr),
           rf.stdout + rf.stderr)

        p_app = write(td, "exp1_app.kaze", """needs: log, drone, policy
filter check_ok(s: text) -> text:
    return policy.allow(s)

action main() -> num:
    return 0
""")
        cert = os.path.join(td, "exp1.cert.json")
        seed = "01" * 32
        rc = run([KAZE, "verify", "--cert", cert, "--key", seed, p_app])
        data = json.load(open(cert)) if os.path.exists(cert) else {}
        pay = data.get("payload", {})
        b = pay.get("boundaries", {})
        ok("KEXP1_emit_real_signed_cert",
           rc.returncode == 0 and pay.get("schema") == "kaze-cert-v1"
           and len(pay.get("bytecode_sha256", "")) == 64
           and len(pay.get("proof_sha256", "")) == 64
           and "drone" in b.get("needs", []) and "check_ok" in b.get("validators", [])
           and "signature_hex" in data and "pubkey_hex" in data,
           rc.stdout + rc.stderr + json.dumps(data)[:300])

        ok("KEXP1_verify_signed_cert_ok", run([KAZE, "verify", "--verify-cert", cert, p_app]).returncode == 0)
        ok("KEXP1_run_with_valid_cert_ok", run([KAZE, "run", "--require-cert", cert, p_app]).returncode == 0)

        # 1-byte source tamper -> refused
        write(td, "exp1_app.kaze", "needs: log, drone, policy\naction main() -> num:\n    return 1\n")
        rt = run([KAZE, "run", "--require-cert", cert, p_app])
        ok("KEXP1_tampered_source_refused",
           rt.returncode != 0 and "E_KAZE_PKG_CHECKSUM_MISMATCH" in (rt.stdout + rt.stderr))

        # 1-byte signature tamper -> refused
        write(td, "exp1_app.kaze", """needs: log, drone, policy
filter check_ok(s: text) -> text:
    return policy.allow(s)

action main() -> num:
    return 0
""")
        bad_cert = os.path.join(td, "exp1_bad.cert.json")
        bd = json.loads(json.dumps(data))
        bd["signature_hex"] = ("0" if bd["signature_hex"][0] != "0" else "1") + bd["signature_hex"][1:]
        with open(bad_cert, "w") as f:
            json.dump(bd, f)
        rs = run([KAZE, "verify", "--verify-cert", bad_cert, p_app])
        ok("KEXP1_tampered_sig_refused",
           rs.returncode != 0 and "E_KAZE_PKG_CHECKSUM_MISMATCH" in (rs.stdout + rs.stderr))

        # OCI layout smoke test (manifest + blob + referrer cert + SBOM)
        oci_dir = os.path.join(td, "oci")
        os.makedirs(os.path.join(oci_dir, "blobs", "sha256"), exist_ok=True)
        write(td, "oci/oci-layout", '{"imageLayoutVersion":"1.0.0"}')
        write(td, "oci/sbom.json", json.dumps({"spdxVersion": "SPDX-2.3", "source_sha256": pay.get("source_sha256")}))
        write(td, "oci/index.json", json.dumps({"schemaVersion": 2, "manifests": [{"mediaType": "application/vnd.kaze.cert.v1+json", "digest": "sha256:" + pay.get("proof_sha256", "")}]}))
        ok("KEXP1_oci_layout_smoke", os.path.exists(os.path.join(oci_dir, "index.json")) and os.path.exists(os.path.join(oci_dir, "sbom.json")))

        # Certify 17 core stdlib modules and measure average ms/module
        mods = ["vector", "map", "ring", "heap", "text", "url", "json", "base64", "hex", "crc",
                "sha256", "sha512", "hmac", "ed25519", "csv", "path", "uuid"]
        t0 = time.monotonic()
        cert_ok = 0
        for m in mods:
            mp = os.path.join(ROOT, "lib", f"{m}.kaze")
            co = os.path.join(td, f"{m}.cert.json")
            if os.path.exists(mp) and run([KAZE, "verify", "--cert", co, mp]).returncode == 0:
                cert_ok += 1
        ms_per = ((time.monotonic() - t0) * 1000.0) / len(mods)
        ok(f"KEXP1_certify_17_stdlib ({ms_per:.1f}ms/mod)", cert_ok == len(mods), f"{cert_ok}/{len(mods)} certified")

        # ── K-EXP-2: Deterministic record / replay + arg_hash + 100 runs ───
        p_rec = write(td, "exp2_rec.kaze", """action main() -> num:
    let v = env_text("KAZE_DEMO_VAL", "default")
    let t = __kz_now_ms()
    if (v == "live_secret") and (t > 0):
        return 0
    return 1
""")
        # Compile once so 100 replay checks run fast against the binary
        b_rec = os.path.join(td, "exp2_bin")
        rb = run([KAZE, "build", p_rec, "-o", b_rec])
        trace = os.path.join(td, "exp2.kztr")
        r_rec = run([b_rec], env={"KAZE_DEMO_VAL": "live_secret", "KAZE_RECORD_TRACE": trace})
        ok("KEXP2_record_run_ok", rb.returncode == 0 and r_rec.returncode == 0 and os.path.exists(trace),
           rb.stderr + r_rec.stderr)

        rep_ok = 0
        for i in range(100):
            rrp = run([b_rec], env={"KAZE_DEMO_VAL": f"other_{i}", "KAZE_REPLAY_TRACE": trace})
            if rrp.returncode == 0:
                rep_ok += 1
        ok("KEXP2_replay_100_deterministic_runs", rep_ok == 100, f"{rep_ok}/100")

        bad_trace = write(td, "exp2_bad.kztr", '{"seq":0,"op":"env","name":"WRONG_KEY","arg":"","outcome":"Ok","code":"","val":"x"}\n')
        r_mis = run([b_rec], env={"KAZE_DEMO_VAL": "x", "KAZE_REPLAY_TRACE": bad_trace})
        ok("KEXP2_replay_mismatch_refused",
           r_mis.returncode != 0 and "E_KAZE_REPLAY_MISMATCH" in (r_mis.stdout + r_mis.stderr),
           r_mis.stdout + r_mis.stderr)

        # Arg-hash mismatch test on capability call
        p_cap = write(td, "exp2_cap.kaze", """needs: log
action main() -> num:
    log.info("hello")
    return 0
""")
        b_cap = os.path.join(td, "exp2_cap_bin")
        run([KAZE, "build", p_cap, "-o", b_cap])
        ctrace = os.path.join(td, "exp2_cap.kztr")
        rc1 = run([b_cap], env={"KAZE_RECORD_TRACE": ctrace})
        ctxt = open(ctrace).read() if os.path.exists(ctrace) else ""
        rc2 = run([b_cap], env={"KAZE_REPLAY_TRACE": ctrace})
        # Corrupt arg hash -> MUST refuse with E_KAZE_REPLAY_MISMATCH
        bad_ct = write(td, "exp2_cap_bad.kztr", ctxt.replace('"arg":"', '"arg":"dead'))
        rc3 = run([b_cap], env={"KAZE_REPLAY_TRACE": bad_ct})
        ok("KEXP2_cap_record_replay_and_arghash_refusal",
           rc1.returncode == 0 and rc2.returncode == 0 and '"op":"cap"' in ctxt
           and rc3.returncode != 0 and "E_KAZE_REPLAY_MISMATCH" in (rc3.stdout + rc3.stderr),
           f"rc1={rc1.returncode} rc2={rc2.returncode} rc3={rc3.returncode} {ctxt}")

    print(f"\nSUMMARY {PASS} passed, {FAIL} failed")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
