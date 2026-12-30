#!/usr/bin/env bash
# legal-check.sh -- Lightweight licensing, attribution, and clean-room hygiene gate.
# Enforces RULES.md §1.7, §2.1, and §2.2 on tracked files in kaze/.
set -euo pipefail

cd "$(dirname "$0")/.."
fail=0

# 1. Required license files must exist.
for lic in LICENSE dist/qbe/LICENSE editors/vscode/LICENSE; do
    if [ ! -s "$lic" ]; then
        echo "legal-check: FAIL missing required license file: $lic" >&2
        fail=1
    fi
done

# 2. Scan tracked source/docs (excluding generated monoliths, archive, and this script)
#    for incompatible copyleft/proprietary license markers.
bad_lic="$(git grep -inE '\b(GPL-[23]|AGPL|LGPL|SSPL|CDDL|All rights reserved)\b' \
    -- ':!dist/kaze.c' ':!dist/kaze_embed.c' ':!archive' ':!scripts/legal-check.sh' || true)"
if [ -n "$bad_lic" ]; then
    echo "legal-check: FAIL incompatible license marker in tracked files:" >&2
    echo "$bad_lic" >&2
    fail=1
fi

# 3. Scan tracked files for unauthorized third-party brand attributions or copy notices.
bad_attr="$(git grep -inE '\b(blood-lang|anomalyco|jkindrix|blood-inspired|copied from|stolen from|verbatim from)\b' \
    -- ':!dist/kaze.c' ':!dist/kaze_embed.c' ':!archive' ':!scripts/legal-check.sh' || true)"
if [ -n "$bad_attr" ]; then
    echo "legal-check: FAIL disallowed attribution or copy marker in tracked files:" >&2
    echo "$bad_attr" >&2
    fail=1
fi

# 4. Warn (non-fatal unless --strict) if adapted permissive files lack a companion license file.
if git grep -q 'pico-sdk' -- targets/rp2040/boot2_generic.S 2>/dev/null; then
    if [ ! -s targets/rp2040/LICENSE.pico-sdk ]; then
        echo "legal-check: WARN targets/rp2040/boot2_generic.S notes BSD-3-Clause pico-sdk origin; add upstream license text at targets/rp2040/LICENSE.pico-sdk" >&2
        if [ "${1:-}" = "--strict" ]; then
            fail=1
        fi
    fi
fi

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "legal-check: PASS"
