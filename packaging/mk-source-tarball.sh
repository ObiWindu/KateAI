#!/usr/bin/env bash
# Create kateai-<version>.tar.gz from the current tree for distro packagers.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="$(sed -n 's/^project(kateai VERSION \([^ ]*\).*/\1/p' "${ROOT}/CMakeLists.txt" | head -1)"
VERSION="${VERSION:-1.1.1}"
DIST="${ROOT}/packaging/dist"
NAME="kateai-${VERSION}"
STAGE="$(mktemp -d)"
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/${NAME}" "${DIST}"
# Use tracked paths and current working-tree contents, including local source edits.
# -c safe.directory: CI container jobs run as root over a runner-owned
# checkout, which git otherwise rejects as "dubious ownership". Scoped to
# this read-only invocation and this tree; no global config is mutated.
git -c "safe.directory=${ROOT}" -C "${ROOT}" ls-files --cached -z > "${STAGE}/tracked"
while IFS= read -r -d '' path; do
    if [[ -f "${ROOT}/${path}" || -L "${ROOT}/${path}" ]]; then
        printf '%s\0' "${path}"
    fi
done < "${STAGE}/tracked" > "${STAGE}/manifest"
tar -C "${ROOT}" --null --no-recursion -T "${STAGE}/manifest" -cf - \
    | tar -C "${STAGE}/${NAME}" -xf -

# Debian helpers live under packaging/debian; native packages expect debian/.
rm -rf "${STAGE}/${NAME}/debian"
cp -a "${STAGE}/${NAME}/packaging/debian" "${STAGE}/${NAME}/debian"
chmod +x "${STAGE}/${NAME}/debian/rules"

OUT="${DIST}/${NAME}.tar.gz"
tar -C "${STAGE}" -czf "${OUT}" "${NAME}"
printf '%s\n' "${OUT}"
