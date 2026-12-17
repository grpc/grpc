# grpc-supplychain

The goal here is to provide the functionality to produce a complete SBOM file in
CycloneDX JSON format. It should be fairly straightforward to add functionality
to generate other formats as well, in particular SPDX.

## Assumptions

- The project uses Bazel
- Git (>=2.32 for running tests) and Bazel are available
  - Both `git` and `bazel` commands are invoked with `exec.Command`
- Any package for which Bazel provides a hash for the version uses Git for
  version control, and comes with a usable URL for `git clone`
- All packages can be found in `cmd/main/cpe_lookup.go` in
  `cpeProductsNvdListed`, `cpeProductsCveListed`, or `cpeOmitted`
  - Trying to generate SBOM files should panic if this assumption does not hold,
    in which case `cpe_lookup.go` needs to be edited
- All packages listed in `cpeProductsNvdListed` or `cpeProducedCveListed` can be
  found in the NVD
  - This can be verified by running `go run ./cmd/main/main.go --verify_cpes`
    with the environment variable `NVD_API_KEY` set to a valid API key
- The binary is executed from the Bazel project itself, and not within another,
  nested Bazel project
  - Or else an appropriate path is supplied via the `--workspace` flag

## Fetching dependencies

The main source of truth for dependencies here is the output from running Bazel
commands. `bazel mod graph` lists `bazel_dep` modules and what they require.

The approach for handling extension hubs is to target relevant files for a
extension hub. Right now, the only thing that gets handled this way is `pip` via
`requirements.bazel.lock`, and the way this file gets handled depends pretty
closely on its formatting. (For instance, `# via ...` lines are used to get
dependency graph edges.) If `npm` were also to be used to manage dependencies,
it would need similarly bespoke handling.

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
out).

Note that the outputs of `bazel mod graph` frequently include `bcr` versions.
These _usually_ correspond to versioning in the upstream source, but this isn't
guaranteed. On the principle that false confidence is especially pernicious
here, `bcr` versions are ignored for generating CPEs.

Note also that the current code is more permissive for passing versions to
CycloneDX. In cases where Bazel records a bcr version, for instance, it uses a
wildcard for the CPE version, but the Bazel version for the CycloneDX file
generation.

## Build dependencies

Although dev dependencies can be included or excluded using the
`--ignore_dev_dependency` flag, for now build dependencies are included. It's a
bit more complicated to make including these optional.

## Patches

Currently, patches are ignored. But they could be included as fields in the
relevant structs. The CycloneDX SBOM format has `pedigree.patches` for recording
this.

## Licenses

Currently, license data is just ignored.

## Build

For now, it seems simpler to build and run this simply as a Go project.

## Usage

The binary can be run with the following options:

- -o/-output: a file path, a directory (writes sbom.cdx.json there) or - for
  stdout. The default is the workspace directory.
- -f/-format: only cyclonedx for now.
- -workspace
- -ignore_dev_dependency
- -verify_cpes: if passed, SBOM generation gets bypassed, and instead checks are
  run that all the CPEs in `cmd/main/cpe_lookup.go` are present in or absent
  from the NVD, as appropriate. Note that this doesn't really tell us very much
  about whether the CPEs listed as absent are really absent, since if they ever
  get added there's no guarantee that the fake CPE (which is just a guess) will
  actually find it.

If these are omitted, then a file with the name `sbom.cdx.json` gets created in
the current working directory, and dev dependencies are included.
