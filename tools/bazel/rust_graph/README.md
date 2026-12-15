# Building Common's Rust crate from a consumer's own Cargo.lock

Cargo builds a repository's Rust program from that repository's `Cargo.lock`,
with `swss-common` compiled inside the same crate graph. A Bazel build can do
the same: the repository reads its own lock through a rules_rs
`crate.from_cargo` hub, and Common's crate is compiled in that hub from the
`swss-common` source the lock names. Make and Bazel then build the same
locked versions, and a dependency update is one pull request in one repository.

Common's own Rust targets and tests in `//tools/bazel/own_rust` already build
this way, from Common's `Cargo.lock` (the `swss_common_crates` hub, a root-only
dev dependency that consuming modules never evaluate). The public
`//crates/...` targets stay on `@sonic_rust_deps` until every consumer has
moved.

## What a consumer adds to its MODULE.bazel

```starlark
crate = use_extension("@rules_rs//rs:extensions.bzl", "crate")
crate.from_cargo(
    name = "<repo>_crates",
    cargo_lock = "//:Cargo.lock",
    cargo_toml = "//:Cargo.toml",
    platform_triples = [
        "aarch64-unknown-linux-gnu",
        "x86_64-unknown-linux-gnu",
    ],
    use_legacy_rules_rust_platforms = True,
)

# Common's C++ library and its bindings come from the sonic-swss-common
# module; build.rs copies the bindings instead of running bindgen.
crate.annotation(
    build_script_data = ["@sonic_swss_common//crates/swss-common:bindings.rs"],
    build_script_env = {
        "SWSS_COMMON_BINDINGS": "$(execpath @@sonic-swss-common+//crates/swss-common:bindings.rs)",
    },
    crate = "swss-common",
    link_deps = ["@sonic_swss_common//:libswsscommon_shared"],
    repositories = ["<repo>_crates"],
)
use_repo(crate, sonic_rust_deps = "<repo>_crates")
```

The `build_script_env` label is expanded inside the generated crate
repository, which has no apparent name for Common, so it uses the canonical
name `@@sonic-swss-common+` (Bazel 8's name for a module with one version; a
`multiple_version_override` would change it). Rust targets then depend on
`@sonic_rust_deps//:swss-common` and on the crate names in the lock.

## Checks for the consumer's CI

1. The lock agrees with the manifests: `cargo metadata --locked` (rules_rs
   does not notice a dependency that is missing from the lock).
2. One crate graph per binary:
   `bazel run @sonic_swss_common//tools/bazel/rust_graph:one_graph -- --hub <repo>_crates <targets>`.
3. Common's Rust source is the commit of Common's C++: the `swss-common` git
   rev in `Cargo.lock` equals the commit in the `sonic-swss-common` module
   version: `bazel run @sonic_swss_common//tools/bazel/rust_graph:common_rev -- .`.
   A path dependency passes by construction.
