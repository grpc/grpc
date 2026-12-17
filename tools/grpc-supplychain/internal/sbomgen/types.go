package sbomgen

import "time"

type SbomProperty struct {
	Name  string
	Value string
}

type SbomExternalRef struct {
	Url     string
	Type    string // e.g. source-distribution, "vcs"
	Comment string
	Hashes  []string // in format `<alg>-<hex>`
}

type SbomDep struct {
	Key  string
	Name string
	// version from the initial action that finds the dependency
	// e.g. `bazel mod graph` or reading requirements.bazel.txt
	Version            string
	InferredVersion    string // preferred over Version for CPE
	ApparentName       string
	DependsOn          []string
	BomRef             string
	Cpe                string
	FakeCpe            string
	Description        string
	Licenses           []string
	ExternalReferences []SbomExternalRef
	Purl               string
	Type               string
	Hash               []string // usually one hash, but several e.g. for pip deps, with format `<alg>-<hex>`
	Properties         []SbomProperty
}

type BomMetadata struct {
	Timestamp   time.Time
	ToolName    string
	ToolVersion string
}
