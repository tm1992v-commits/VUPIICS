#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
# Installs a git pre-commit hook that blocks any commit removing a license or a notice.
cd "$(dirname "$0")/../.." || exit 2
hook=.git/hooks/pre-commit
printf '#!/usr/bin/env bash\nexec tools/licenses/check_licenses.sh\n' > "$hook" && chmod +x "$hook" && echo "hook installed: $hook"
