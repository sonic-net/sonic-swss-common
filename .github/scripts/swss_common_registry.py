#!/usr/bin/env python3
"""Prepare native SWSS Common registry releases with a version-only patch."""

import difflib
import io
import json
from pathlib import PurePosixPath
import re
import shutil
import tarfile

from registry_common import (
    PublicationPending, integrity, json_bytes, module_version, read_file, require, sha256,
)


MODULE = "sonic-swss-common"
UPSTREAM = "sonic-net/" + MODULE
VERSION = re.compile(r"([0-9]+)\.([0-9]+)\.([0-9]+)-([0-9a-f]{40})")
PATCH = "0001-module-version.patch"
SOURCE_FILES = {"MODULE.bazel", "BUILD.bazel", "common/dbconnector.cpp"}


def versions(registry):
    metadata = json.loads(read_file(registry / "modules" / MODULE / "metadata.json"))
    require(isinstance(metadata.get("versions"), list), "Missing Common registry versions")
    active = [version for version in metadata["versions"]
              if version not in metadata.get("yanked_versions", {})]
    require(active and all(isinstance(item, str) and VERSION.fullmatch(item) for item in active),
            "Unsupported Common version convention")
    return metadata, sorted(active, key=lambda item: tuple(
        int(part) for part in VERSION.fullmatch(item).groups()[:3]) + (item,))


def published_version(registry, commit):
    _, active = versions(registry)
    matches = [version for version in active if version.endswith("-" + commit)]
    if not matches:
        raise PublicationPending("No published Common registry version for " + commit)
    return matches[-1]


def recipe(registry, version):
    directory = registry / "modules" / MODULE / version
    source = json.loads(read_file(directory / "source.json"))
    commit = VERSION.fullmatch(version).group(4)
    require(set(source) == {"url", "strip_prefix", "integrity", "patches", "patch_strip"}
            and source["patch_strip"] == 1 and set(source["patches"]) == {PATCH},
            "Common source recipe changed; manual packaging review is required")
    require(source["url"] == f"https://github.com/{UPSTREAM}/archive/{commit}.tar.gz"
            and source["strip_prefix"] == MODULE + "-" + commit,
            "Common source must identify the matching upstream commit")
    require(integrity(read_file(directory / "patches" / PATCH)) == source["patches"][PATCH],
            "Version patch integrity mismatch")
    require(module_version(read_file(directory / "MODULE.bazel").decode(), MODULE) == version,
            "Common registry module differs from its release")
    presubmit = json.loads(read_file(directory / "presubmit.json"))
    require(set(presubmit["architectures"]) == {"amd64", "arm64"},
            "Common presubmit must validate AMD64 and ARM64")
    return directory, source


def archive_files(archive, commit, names):
    records = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as stream:
        for member in stream:
            path = PurePosixPath(member.name)
            require(path.parts and not path.is_absolute() and ".." not in path.parts
                    and path.parts[0] == MODULE + "-" + commit, "Unexpected Common archive path")
            name = "/".join(path.parts[1:])
            if name in names:
                require(member.isfile() and name not in records, "Unsafe or duplicate Common source: " + name)
                records[name] = stream.extractfile(member).read()
    require(names <= records.keys(), "Common source inventory is incomplete")
    return records


def version_patch(original, published):
    return "".join(difflib.unified_diff(
        original.splitlines(keepends=True), published.splitlines(keepends=True),
        fromfile="a/MODULE.bazel", tofile="b/MODULE.bazel",
    )).encode()


def prepare_release(registry, commit, archive, old_archive):
    require(re.fullmatch(r"[0-9a-f]{40}", commit), "Expected full upstream commit SHA")
    metadata, active = versions(registry)
    require(not any(item.endswith("-" + commit) for item in metadata["versions"]),
            "Common commit is already published or yanked")
    previous = active[-1]
    template, old_source = recipe(registry, previous)
    require(integrity(old_archive) == old_source["integrity"], "Previous source integrity mismatch")
    old_commit = VERSION.fullmatch(previous).group(4)
    original = archive_files(old_archive, old_commit, {"MODULE.bazel"})["MODULE.bazel"].decode()
    published = read_file(template / "MODULE.bazel").decode()
    require(module_version(original, MODULE, previous) == published
            and version_patch(original, published) == read_file(template / "patches" / PATCH),
            "Existing Common packaging is not a version-only patch; manual review is required")
    presubmit = json.loads(read_file(template / "presubmit.json"))
    preparation = presubmit.get("test_runtime_preparation", {})
    script = preparation.get("script", "")
    require(script and not PurePosixPath(script).is_absolute() and ".." not in PurePosixPath(script).parts,
            "Common presubmit must identify its runtime preparation script")
    files = archive_files(archive, commit, SOURCE_FILES | {script})
    require(sha256(files[script]) == preparation.get("sha256"),
            "Runtime preparation script changed; update the registry presubmit manually")
    upstream = files["MODULE.bazel"].decode()
    require(module_version(upstream, MODULE, module_version(original, MODULE)) == original,
            "Module metadata changed; update the registry consumer recipe manually")
    native_version = module_version(upstream, MODULE)
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", native_version),
            "Unsupported upstream Common version convention")
    major, minor, patch, _ = VERSION.fullmatch(previous).groups()
    numbers = max((int(major), int(minor), int(patch) + 1),
                  tuple(int(part) for part in native_version.split(".")))
    version = ".".join(map(str, numbers)) + "-" + commit
    destination = template.parent / version
    require(not destination.exists(), "Common candidate already exists")
    require(all(not path.is_symlink() for path in template.rglob("*")), "Symlink in Common recipe")
    declaration = module_version(upstream, MODULE, version)
    shutil.copytree(template, destination)
    (destination / "MODULE.bazel").write_text(declaration)
    (destination / "patches" / PATCH).write_bytes(version_patch(upstream, declaration))
    source = dict(old_source, url=f"https://github.com/{UPSTREAM}/archive/{commit}.tar.gz",
                  strip_prefix=MODULE + "-" + commit, integrity=integrity(archive),
                  patches={PATCH: integrity(read_file(destination / "patches" / PATCH))})
    (destination / "source.json").write_bytes(json_bytes(source))
    (destination / "README.md").write_text(
        f"# {MODULE} {version}\n\n"
        f"Source: https://github.com/{UPSTREAM}/commit/{commit}\n\n"
        "Uses upstream Bazel files with a regenerated version-only patch.\n"
        f"Retains the reviewed AMD64 and ARM64 presubmit from `{previous}`.\n"
        "Registry CI must build and test this candidate before merging.\n"
    )
    metadata["versions"].append(version)
    (template.parent / "metadata.json").write_bytes(json_bytes(metadata))
    recipe(registry, version)
    return version
