# grpc-supplychain

The goal here is to package the project with the functionality to produce a
complete SBOM file in CycloneDX JSON format.

## Assumptions

- The project uses Bazel
- Git (>=2.32 for running tests) and Bazel are available
  - Both `git` and `bazel` commands are invoked with `exec.Command`
- Any package for which Bazel provides a hash for the version uses Git for
  version control, and comes with a usable URL for `git clone`
- All packages can be found in `cmd/gen-metadata/cpe_lookup.go` in `cpeProducts`
  or `cpeOmitted`
  - Trying to generate SBOM files should panic if this assumption does not hold,
    in which case `cpe_lookup.go` needs to be edited
- All packages listed in `cpeProducts` can be found in the NVD
  - This can be verified by running `cmd/main/main.go --verify_cpes`
- The binary is executed from the Bazel project itself, and not within another,
  nested Bazel project
  - Or else an appropriate path is supplied via the `--workspace` flag

## Fetching dependencies

The source of truth for dependencies here is the output from running Bazel
commands. `bazel mod graph` lists `bazel_dep` modules and what they require.
This doesn't include repositories that an extension pulls in during the build,
such as `rules_python` pulling in `pip` packages from `requirements.bazel.lock`.

## Fetching version

Ideally, the Bazel output provides a version usable for the CPE format. If it
provides a commit hash instead, we use `git describe` to try to find a tag that
supplies the version, otherwise we provision `*` as the version. This means that
in some cases the generated CPE will be overly inclusive, i.e. we'll match CVEs
that the actual package has since patched.

In cases where the version data is given in some other format, e.g. in the
package's `MODULE.bazel` file (as with `envoy_api`), we wind up using `*`. Once
it's clear that a few version formats are the most common issues here, we could
add further heuristics for capturing these (e.g. parsing the package's
`MODULE.bazel` file).

For now, we only try to resolve the CPE version with `git describe` for PURLs
with the type `github`, but it would be very trivial to extend this to other git
platforms (and the code to do so is already present, but currently commented
out). Whenever the PURL type is `generic`, we just use `*`.

Note that the outputs of `bazel mod graph` frequently include `bcr` versions.
These _usually_ correspond to versioning in the upstream source, but this isn't
guaranteed. On the principle that false confidence is especially pernicious
here, `bcr` versions are ignored.

## Build dependencies

Although dev dependencies can be included or excluded using the
`--ignore_dev_dependency` flag, for now build dependencies are included. It's a
bit more complicated to make including these optional.

## Patches

Currently, patches are ignored. But they could be included as fields in the
relevant structs. The CycloneDX SBOM format has `pedigree.patches` for recording
this.

## Build

For now, it seems simpler to build and run this simply as a Go project, so Bazel
files have been removed.
