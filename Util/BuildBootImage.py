import argparse
import io
import pathlib
import re
import tarfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("archive", type=pathlib.Path)
    parser.add_argument("--manifest", required=True, type=pathlib.Path)
    parser.add_argument("entries", nargs="+")
    args = parser.parse_args()

    entries = []
    names = set()
    for entry in args.entries:
        target, separator, path = entry.partition("=")
        if not separator or not target:
            parser.error(f"invalid boot image entry: {entry}")

        executable = pathlib.Path(path)
        name = executable.name
        if name in names:
            parser.error(f"duplicate boot image member name: {name}")
        if not executable.is_file():
            parser.error(f"boot image target {target} does not exist: {executable}")

        names.add(name)
        entries.append((executable, name))

    args.archive.parent.mkdir(parents=True, exist_ok=True)
    order = args.manifest.read_text(encoding="utf-8")
    ordered_names = []
    namespace_seen = False
    mounts = set()
    for number, line in enumerate(order.splitlines(), 1):
        fields = line.split()
        if not fields:
            continue
        name, *metadata = fields
        if name not in names or name in ordered_names:
            parser.error(f"invalid or duplicate service on manifest line {number}: {name}")
        if metadata == ["namespace"]:
            if namespace_seen:
                parser.error("boot manifest contains multiple namespace services")
            namespace_seen = True
        elif metadata:
            if len(metadata) != 2 or metadata[0] != "filesystem":
                parser.error(f"invalid service metadata on manifest line {number}")
            mount = metadata[1]
            if not namespace_seen:
                parser.error("filesystem service precedes the namespace service")
            if not re.fullmatch(r"[A-Za-z0-9_.-]+:", mount) or len(mount) > 512:
                parser.error(f"invalid mount prefix on manifest line {number}")
            if mount in mounts:
                parser.error(f"duplicate mount prefix: {mount}")
            mounts.add(mount)
        if not ordered_names and metadata:
            parser.error("the initial loader cannot have service metadata")
        ordered_names.append(name)
    if set(ordered_names) != names:
        parser.error("boot manifest must list every boot image executable exactly once")

    with tarfile.open(args.archive, "w", format=tarfile.USTAR_FORMAT) as archive:
        for executable, name in entries:
            archive.add(executable, arcname=name, recursive=False)
        info = tarfile.TarInfo("load-order.txt")
        data = order.encode("utf-8")
        info.size = len(data)
        info.mode = 0o644
        info.mtime = 0
        archive.addfile(info, io.BytesIO(data))


if __name__ == "__main__":
    main()
