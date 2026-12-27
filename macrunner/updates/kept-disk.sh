#!/usr/bin/env bash
# The disk that each version leaves behind for the ones after it (docs/SYSTEM-DISK-DESIGN.md 7.7): a person's, with
# its key and a page that says what is on it, made by tools/interactive/ls-kept-disk.exp with LS_KEEP_DISK.
#
# usage: kept-disk.sh pack <directory> <file>        one file, for a release to carry; the holes stay holes
#        kept-disk.sh unpack <file> <new directory>
#        kept-disk.sh fetch <owner/repository> <directory>
#                      the disk of each version that is out and that <directory> has not yet, and there the page `out`,
#                      which names them all for ls-kept-disk.exp. It asks GitHub with `gh`. A version without a disk is
#                      an error: nobody would see that it is not tried
#        kept-disk.sh tried <owner/repository> <directory>
#                      an error, if a version is out whose disk was not tried by the run that made this one
set -euo pipefail
die() { echo "kept-disk.sh: $*" >&2; exit 1; }
usage() { die "usage: kept-disk.sh pack <directory> <file> | unpack <file> <new directory> | fetch <owner/repository> <directory> | tried <owner/repository> <directory>"; }

# The first version whose disk every later one has to start with. Those before the beta may be left out by it: a version
# for tests puts its system beside the old one, and does not take over what that one has written.
SINCE=0
FILES=(pool.img pool.key kept)
PAGE='thylacine kept disk 1'
LIST='thylacine versions out 1'
PART=
trap '[ -z "$PART" ] || rm -rf "${PART:?}"' EXIT

whole() {
    local f
    for f in "${FILES[@]}"; do [ -f "$1/$f" ] && [ ! -L "$1/$f" ] || die "$1 has no $f"; done
    [ "$(head -n 1 "$1/kept")" = "$PAGE" ] || die "$1/kept is not the page of such a disk"
}

# What is in a file that is mostly holes, and where: a hole and as many zeros are the same.
bytes_of() {
    python3 -B -c 'import errno, hashlib, os, sys
f, at, all = os.open(sys.argv[1], os.O_RDONLY), 0, hashlib.sha256()
size = os.fstat(f).st_size
# A volume that knows no holes refuses the question, and then all of it is read.
def seek(at, what, unknown):
    try: return os.lseek(f, at, what)
    except OSError as e: return size if e.errno == errno.ENXIO else unknown
while at < size:
    at = seek(at, os.SEEK_DATA, at)
    at -= at % 65536
    end = max(seek(at, os.SEEK_HOLE, size), at + 65536)
    while at < end:
        b = os.pread(f, 65536, at)
        if b.strip(b"\0"): all.update(b"%d:" % at + b)
        at += 65536
print(size, all.hexdigest())' "$1"
}

unpack() {
    local names
    [ ! -e "$2" ] || die "$2 is there already"
    names=$(tar -tf "$1") || die "$1 cannot be read"
    [ "$names" = "$(printf '%s\n' "${FILES[@]}")" ] || die "$1 has something else in it than such a disk: ${names//$'\n'/, }"
    PART=$2.part
    rm -rf "${PART:?}"
    mkdir -p "$PART"
    tar -xf "$1" -C "$PART"
    whole "$PART"
    mv "$PART" "$2"
    PART=
}

# The versions that are out and count, the oldest first.
versions() {
    local tags tag
    tags=$(gh release list --repo "$1" --exclude-drafts --limit 1000 --json tagName --jq '.[].tagName') || die "GitHub does not say what is out"
    while read -r tag; do
        [[ $tag =~ ^mac-([0-9]+(\.[0-9]+)*)$ ]] || continue
        [ "$(printf '%s\n%s\n' "$SINCE" "${BASH_REMATCH[1]}" | sort -V | head -n 1)" = "$SINCE" ] || continue
        echo "${BASH_REMATCH[1]}"
    done <<< "$tags" | sort -V
}

case "${1:-}:$#" in
pack:3)
    whole "$2"
    [ ! -e "$3" ] || die "$3 is there already"
    PART=$3.part
    rm -rf "${PART:?}"
    mkdir "$PART"
    # Nothing of whoever packs it: neither their name, nor what macOS notes beside a file.
    COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata --uid 0 --gid 0 --uname '' --gname '' -cJf "$PART/packed" -C "$2" "${FILES[@]}"
    (unpack "$PART/packed" "$PART/again")
    for f in "${FILES[@]}"; do
        was=$(bytes_of "$2/$f") && is=$(bytes_of "$PART/again/$f") || die "whether $f comes out as it went in cannot be told"
        [ -n "$was" ] && [ "$was" = "$is" ] || die "$f does not come out as it went in"
    done
    mv "$PART/packed" "$3" ;;
unpack:3) unpack "$2" "$3" ;;
fetch:3)
    repo=$2 dir=$3 got=0 n=0
    out=$(versions "$repo") || exit 1
    mkdir -p "$dir"
    rm -f "$dir/out"
    for v in $out; do
        n=$((n + 1))
        if [ -e "$dir/$v" ]; then whole "$dir/$v"; continue; fi
        rm -f "$dir/disk-$v.tar.xz"
        gh release download "mac-$v" --repo "$repo" --pattern "disk-$v.tar.xz" --dir "$dir" && [ -f "$dir/disk-$v.tar.xz" ] ||
            die "version $v is out, and its disk cannot be had: nothing says whether a newer one starts with it"
        unpack "$dir/disk-$v.tar.xz" "$dir/$v"
        rm "$dir/disk-$v.tar.xz"
        got=$((got + 1))
    done
    # Last, and only when each of them is there.
    printf '%s\n' "$LIST" $out > "$dir/out"
    echo "$n version(s) out, $got disk(s) fetched into $dir" ;;
tried:3)
    whole "$3"
    out=$(versions "$2") || exit 1
    tried=$(sed -n 's/^tried //p' "$3/kept")
    [ -n "$tried" ] || die "$3/kept does not say which older disks were tried"
    missing=
    for v in $out; do case " ${tried//[\{\}]/ } " in *" $v "*) ;; *) missing="$missing $v" ;; esac; done
    [ -z "$missing" ] || die "out, and not tried by the run that made $3:$missing. First fetch, then ls-kept-disk"
    echo "tried with the disk of each version that is out: ${out:-there is none}" | tr '\n' ' '; echo ;;
*) usage ;;
esac
