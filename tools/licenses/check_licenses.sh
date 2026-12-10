#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Checks that licenses, notices and the AI rules of VUPIICS are still in place.
cd "$(dirname "$0")/../.." || exit 2
fail=0
for f in LICENSE COPYING AUTHORS.md docs/license.txt LICENSING.md LICENSING.it.md THIRD_PARTY_NOTICES.md branding/LICENSE.md AGENTS.md; do
  [ -s "$f" ] || { echo "MISSING: $f"; fail=1; }
done
grep -q "GNU GENERAL PUBLIC LICENSE" COPYING || { echo "COPYING: full GPL-3.0 text missing"; fail=1; }
grep -q "## License protection" AGENTS.md || { echo "AGENTS.md: section License protection missing"; fail=1; }
grep -q "TheMelooh" LICENSING.md || { echo "LICENSING.md: author missing"; fail=1; }
grep -q "Randy Davis" LICENSING.md || { echo "LICENSING.md: VPX authors missing"; fail=1; }
while IFS=$'\t' read -r f mark; do
  case "$f" in ''|'#'*) continue;; esac
  if [ ! -f "$f" ]; then continue; fi
  head -c 600 "$f" | grep -qF "$mark" || { echo "HEADER REMOVED: $f (needs '$mark')"; fail=1; }
done < tools/licenses/headers.txt
if [ $fail -ne 0 ]; then
  echo "FAILED: a license or a notice was removed. Put it back (see LICENSING.md). Removing it is not allowed."
  exit 1
fi
echo "OK: licenses, notices and AI rules in place"
