#!/bin/bash
# Unpack every *.zst below a directory to its name without the .zst suffix
# (foo.ko.zst -> foo.ko, foo.bin.zst -> foo.bin), removing the compressed file.
# Symlinks ending in .zst are renamed the same way and their targets rewritten,
# so links between compressed files keep working.
#
# Usage: unzst.sh <dir>
set -euo pipefail

DIR="${1:-}"
if [[ -z "${DIR}" || ! -d "${DIR}" ]]; then
  echo "Usage: ${0##*/} <dir>" >&2
  exit 1
fi

# regular files; -f overwrites a stale uncompressed copy, --rm drops the .zst
count=0
while IFS= read -r -d '' f; do
  unzstd -q -f --rm -- "${f}"
  count=$((count + 1))
done < <(find "${DIR}" -type f -name '*.zst' -print0)

# symlinks
while IFS= read -r -d '' l; do
  target="$(readlink -- "${l}")"
  ln -sfn -- "${target%.zst}" "${l%.zst}"
  rm -- "${l}"
  count=$((count + 1))
done < <(find "${DIR}" -type l -name '*.zst' -print0)

echo "[+] unpacked ${count} .zst entries under ${DIR}"
