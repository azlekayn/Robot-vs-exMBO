# shellcheck shell=bash
# The exact 1/x, 1/sqrt(x) rewrite (scripts/isa_rewrite.py) decodes x86 with iced-x86 1.21.0 (MIT). The
# host's Python has no such module, and a player without the rewrite is refused by every room of players
# who have it. The wheel is PyPI's, unchanged; the Windows package takes the same version.
# stage_python_modules <repository> <share>: beside the scripts, where Python looks first.
stage_python_modules() {
    local wheels=$1/packaging/deck/python scripts=$2/scripts
    (cd "$wheels" && sha256sum --quiet -c SHA256SUMS) || { echo "Python module digest mismatch" >&2; return 1; }
    python3 -m zipfile -e "$wheels"/iced_x86-*.whl "$scripts" || return 1
    python3 -B -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import isa_rewrite; sys.exit(isa_rewrite.iced_x86 is None)' "$scripts" ||
        { echo "the staged isa_rewrite.py cannot load iced_x86" >&2; return 1; }
}
