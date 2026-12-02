#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -lt 2 ] || [ ! -d "$2" ]; then
    echo "Usage: $0 output-image source-directory [system-executable ...]" >&2
    exit 1
fi

output="$1"
source="$2"
shift 2
mkdir -p "$(dirname "$output")"
work_dir="$(mktemp -d "${output}.XXXXXX")"
image="$work_dir/initramfs.img"

cleanup() {
    rm -f "$image"
    rmdir "$work_dir"
}
trap cleanup EXIT

"${MKFS_FAT:-mkfs.fat}" --invariant -F 32 -S 512 -s 1 \
    -n 'DHOS INITRD' -C "$image" 65536

export LC_ALL=C
shopt -s dotglob nullglob

copy_directory() {
    local directory="$1"
    local destination="$2"
    local entry name

    for entry in "$directory"/*; do
        name="${entry##*/}"
        if [ "$name" = .gitkeep ]; then
            continue
        fi

        if [ -L "$entry" ]; then
            echo "Unsupported initramfs symlink: $entry" >&2
            return 1
        elif [ -d "$entry" ]; then
            "${MMD:-mmd}" -i "$image" "$destination$name"
            copy_directory "$entry" "$destination$name/"
        elif [ -f "$entry" ]; then
            "${MCOPY:-mcopy}" -m -i "$image" "$entry" "$destination$name"
        else
            echo "Unsupported initramfs entry: $entry" >&2
            return 1
        fi
    done
}

copy_directory "$source" '::/'
for executable in "$@"; do
    "${MCOPY:-mcopy}" -m -i "$image" "$executable" "::/System/${executable##*/}"
done
mv -f "$image" "$output"
