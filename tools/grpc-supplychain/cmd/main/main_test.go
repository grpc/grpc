package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"testing"

	"github.com/package-url/packageurl-go"

	"grpc-supplychain/internal/sbomgen"
)

func TestMain(m *testing.M) {
	for k, v := range map[string]string{
		"GIT_NO_LAZY_FETCH":   "1",
		"GIT_TERMINAL_PROMPT": "0", "GIT_CONFIG_GLOBAL": os.DevNull,
		"GIT_CONFIG_NOSYSTEM": "1",
	} {
		if err := os.Setenv(k, v); err != nil {
			panic(err)
		}
	}
	m.Run()
}

func getTestDataPath() string {
	_, filename, _, ok := runtime.Caller(0)
	if !ok {
		panic("not able to determine source file location")
	}
	testDir := filepath.Join(filepath.Dir(filename))
	return filepath.Join(testDir, "testdata")
}

func getJsonFilePath() string {
	testDataPath := getTestDataPath()
	return filepath.Join(
		testDataPath, "bazel_mod_graph.json",
	)
}

func getBazelDepGraphData() (*bazelDep, error) {
	jsonFilePath := getJsonFilePath()
	var depGraph bazelDep
	data, err := os.ReadFile(jsonFilePath)
	if err != nil {
		return &depGraph, err
	}
	if err := json.Unmarshal(data, &depGraph); err != nil {
		return &depGraph, err
	}
	return &depGraph, nil
}

func sbomPropertyEqual(a, b sbomgen.SbomProperty) bool {
	return a.Name == b.Name && a.Value == b.Value
}

// sourceDistRef builds an expected source-distribution external reference.
// The comment is passed explicitly (rather than derived with mirrorOf) so the
// fixtures independently check the mirror detection in getPurl.
func sourceDistRef(url, comment string, hashes ...string) sbomgen.SbomExternalRef {
	return sbomgen.SbomExternalRef{Url: url, Type: "source-distribution", Comment: comment, Hashes: hashes}
}

func sbomExternalRefEqual(a, b sbomgen.SbomExternalRef) bool {
	return a.Url == b.Url &&
		a.Type == b.Type &&
		a.Comment == b.Comment &&
		slices.Equal(a.Hashes, b.Hashes)
}

func sbomDepEqual(a, b sbomgen.SbomDep) bool {
	return a.Key == b.Key &&
		a.Name == b.Name &&
		a.Version == b.Version &&
		a.InferredVersion == b.InferredVersion &&
		a.ApparentName == b.ApparentName &&
		a.BomRef == b.BomRef &&
		a.Cpe == b.Cpe &&
		a.FakeCpe == b.FakeCpe &&
		a.Description == b.Description &&
		a.Purl == b.Purl &&
		a.Type == b.Type &&
		slices.Equal(a.DependsOn, b.DependsOn) &&
		slices.Equal(a.Licenses, b.Licenses) &&
		slices.EqualFunc(a.ExternalReferences, b.ExternalReferences, sbomExternalRefEqual) &&
		slices.Equal(a.Hash, b.Hash) &&
		slices.EqualFunc(a.Properties, b.Properties, sbomPropertyEqual)
}

func getSortedDepSlice(depMap map[string]sbomgen.SbomDep) []sbomgen.SbomDep {
	depKeys := slices.Sorted(maps.Keys(depMap))
	var graphDeps []sbomgen.SbomDep
	for _, dep := range depKeys {
		graphDeps = append(graphDeps, depMap[dep])
	}
	return graphDeps

}

// these tests apply only to bazel-managed dependencies

func TestDfsBazelGraph(t *testing.T) {
	depRoot, err := getBazelDepGraphData()
	if err != nil {
		t.Fatalf("unable to fetch bazel dependency graph data from bazel_mod_graph.json with err:\n%s", err)
	}
	depMap := map[string]sbomgen.SbomDep{}
	dfsBazelGraph(*depRoot, depMap)

	bazelDeps := getSortedDepSlice(depMap)

	if !slices.EqualFunc(bazelDeps, expectedGraphDeps, sbomDepEqual) {
		errorMsg := "Error constructing dependency graph from `bazel mod graph --output json`\n\n" +
			fmt.Sprintf("    actual dependencies:\n%v\n\n    expected dependencies:\n%v", bazelDeps, expectedGraphDeps)
		t.Error(errorMsg)
	}
}

// type commandRunner func(dir, name string, args ...string) (stdout, stderr []byte, err error)
var fakeBazelOrGitRunner commandRunner = func(_, commandName string, args ...string) (stdout, stderr []byte, err error) {
	if commandName == "bazel" {
		jsonFilePath := getJsonFilePath()

		jsonBytes, err := os.ReadFile(jsonFilePath)
		if err != nil {
			return jsonBytes, []byte{}, err
		}
		stderrFilePath := filepath.Clean(filepath.Join(filepath.Dir(jsonFilePath), "bazel_mod_graph_error.txt"))
		stderrBytes, err := os.ReadFile(stderrFilePath)
		return jsonBytes, stderrBytes, err
	} else if commandName == "git" {
		switch strings.Join(args, " ") {
		case "remote":
			return []byte("origin\n"), nil, nil
		case "remote get-url origin":
			return []byte("https://github.com/grpc/grpc.git\n"), nil, nil
		case "rev-parse HEAD":
			return []byte(rootHash + "\n"), nil, nil
		default:
			return nil, []byte("fake: unexpected git command"), fmt.Errorf("ERROR: unexpected git command: %v", args)
		}
	} else {
		return []byte{}, []byte{}, errors.New("ERROR: fakeBazelOrGitRunner expects to be called in place of bazel or git")
	}
}

// function variable for dynamic binding
var getDynamicKey func() string

// This is just does a linear scan of the jsonl file for the rule with the matching key
// We use a dynamic binding with getDynamicKey to fetch the right ModuleKey for the dependency
var fakeShowRepoRunner commandRunner = func(_, name string, _ ...string) (stdout, stderr []byte, err error) {
	if name == "git" {
		return nil, []byte("fake: git disabled"), nil
	}
	key := getDynamicKey()
	showRepoPath := filepath.Join(getTestDataPath(), "show_repo.jsonl")
	showRepoErrorPath := filepath.Join(getTestDataPath(), "show_repo_error.txt")
	stderrBytes, err := os.ReadFile(showRepoErrorPath)
	if err != nil {
		return []byte{}, stderrBytes, err
	}
	fileHandle, err := os.Open(showRepoPath)
	if err != nil {
		return []byte{}, stderrBytes, err
	}
	defer fileHandle.Close()
	reader := io.Reader(fileHandle)
	decoder := json.NewDecoder(reader)
	var rule repoRule

	for {
		var raw json.RawMessage
		// This will catch hitting EOF
		if err := decoder.Decode(&raw); err != nil {
			return []byte{}, stderrBytes, err
		}
		json.Unmarshal(raw, &rule)
		// This should always trigger at some point during iteration
		if rule.ModuleKey == key {
			return []byte(raw), stderrBytes, nil
		}

	}
}

func TestAddBazelGraph(t *testing.T) {
	depMap := map[string]sbomgen.SbomDep{}
	addBazelGraph(depMap, fakeBazelOrGitRunner)

	bazelDeps := getSortedDepSlice(depMap)

	if !slices.EqualFunc(bazelDeps, expectedGraphDeps, sbomDepEqual) {
		errorMsg := "Error constructing dependency graph from `bazel mod graph --output json`\n\n" +
			fmt.Sprintf("actual dependencies:\n%v\n\nexpected dependencies:\n%v", bazelDeps, expectedGraphDeps)
		t.Error(errorMsg)
	}
}

var rootHash = "11501e341383c3f4d4e4d06c878326ca5c5e970b"

var fakeRootRunner commandRunner = func(_, _ string, _ ...string) (stdout, stderr []byte, err error) {
	stdoutBytes := []byte("11501e341383c3f4d4e4d06c878326ca5c5e970b\n")
	return stdoutBytes, []byte{}, nil
}

// Also serves as test for getRootPurl.
func TestGetRoot(t *testing.T) {
	name := "grpc"
	version := "1.86.0-dev"
	root := bazelDep{
		Key: "<root>", Name: name, Version: version, ApparentName: "com_github_grpc_grpc",
		Dependencies: []bazelDep{
			{Key: "abseil-cpp@20260526.0", Name: "abseil-cpp", Version: "20260526.0", ApparentName: "com_google_absl"},
			{Key: "bazel_skylib@1.9.0", Name: "bazel_skylib", Version: "1.9.0", ApparentName: "bazel_skylib"},
		},
	}
	rootDep, err := getRoot(root, fakeBazelOrGitRunner)
	if err != nil {
		t.Fatalf("getRoot returned error: %v", err)
	}
	moduleKey := name + "@" + version
	dependencies := []string{"abseil-cpp@20260526.0", "bazel_skylib@1.9.0"}
	purl := "pkg:github/" + name + "/" + name + "@" + rootHash
	expectedRootDep := sbomgen.SbomDep{Key: moduleKey, Name: name, Version: version, ApparentName: "com_github_grpc_grpc", DependsOn: dependencies, BomRef: moduleKey, Purl: purl, Type: "library"}

	if !sbomDepEqual(rootDep, expectedRootDep) {
		t.Errorf("expected root:\n%+v\ngot:\n%+v\n", expectedRootDep, rootDep)
	}
}

func TestGetPurl(t *testing.T) {
	depMap := map[string]sbomgen.SbomDep{}
	addBazelGraph(depMap, fakeBazelOrGitRunner)

	bazelDeps := getSortedDepSlice(depMap)
	if len(bazelDeps) != len(expectedPurls) {
		t.Fatalf("got %d bazel deps, expected %d", len(bazelDeps), len(expectedPurls))
	}
	for i, dep := range bazelDeps {
		// dynamically bind getDynamicKey so fakeShowRepoRunner can access dep.Key
		getDynamicKey = func() string { return dep.Key }
		completeDepMetadata(&dep, fakeShowRepoRunner)
		if expectedPurls[i] != dep.Purl {
			t.Errorf("%s: unexpected PURL generated:\n\ngenerated PURL:\n%s\n\nexpected PURL:\n%s", dep.Key, dep.Purl, expectedPurls[i])
		}
	}
}

func TestMirrorOf(t *testing.T) {
	tests := []struct {
		name         string
		url          string
		wantUpstream string
		wantMirror   bool
	}{
		{
			name:         "grpc mirror of github",
			url:          "https://storage.googleapis.com/grpc-bazel-mirror/github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz",
			wantUpstream: "https://github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz",
			wantMirror:   true,
		},
		{
			name:         "grpc mirror of sourceforge",
			url:          "https://storage.googleapis.com/grpc-bazel-mirror/sourceforge.net/projects/perfmon2/files/libpfm4/libpfm-4.11.0.tar.gz",
			wantUpstream: "https://sourceforge.net/projects/perfmon2/files/libpfm4/libpfm-4.11.0.tar.gz",
			wantMirror:   true,
		},
		{
			name:         "bazel mirror",
			url:          "https://mirror.bazel.build/github.com/bazelbuild/bazel-toolchains/releases/download/4.1.0/bazel-toolchains-4.1.0.tar.gz",
			wantUpstream: "https://github.com/bazelbuild/bazel-toolchains/releases/download/4.1.0/bazel-toolchains-4.1.0.tar.gz",
			wantMirror:   true,
		},
		{
			name: "upstream github url",
			url:  "https://github.com/google/re2/archive/2022-04-01.tar.gz",
		},
		{
			name: "other bucket on storage.googleapis.com",
			url:  "https://storage.googleapis.com/some-other-bucket/github.com/google/re2/archive/2022-04-01.tar.gz",
		},
		{
			name: "grpc mirror prefix with no upstream path",
			url:  "https://storage.googleapis.com/grpc-bazel-mirror/",
		},
		{
			name: "bazel mirror with no upstream path",
			url:  "https://mirror.bazel.build/",
		},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			upstream, isMirror := mirrorOf(tc.url)
			if upstream != tc.wantUpstream || isMirror != tc.wantMirror {
				t.Errorf("mirrorOf(%q) = (%q, %t), want (%q, %t)", tc.url, upstream, isMirror, tc.wantUpstream, tc.wantMirror)
			}
		})
	}
}

func TestProcessUrls(t *testing.T) {
	tests := []struct {
		name    string
		urls    []string
		want    string
		wantErr bool
	}{
		{
			name: "grpc mirror only resolves to github purl",
			urls: []string{"https://storage.googleapis.com/grpc-bazel-mirror/github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz"},
			want: "pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
		},
		{
			name: "bazel mirror only resolves to github purl",
			urls: []string{"https://mirror.bazel.build/github.com/bazelbuild/bazel-toolchains/releases/download/4.1.0/bazel-toolchains-4.1.0.tar.gz"},
			want: "pkg:github/bazelbuild/bazel-toolchains@4.1.0",
		},
		{
			name: "generic fallback prefers upstream url over earlier mirror",
			urls: []string{
				"https://storage.googleapis.com/grpc-bazel-mirror/sourceforge.net/projects/perfmon2/files/libpfm4/libpfm-4.11.0.tar.gz",
				"https://sourceforge.net/projects/perfmon2/files/libpfm4/libpfm-4.11.0.tar.gz/download",
			},
			want: "pkg:generic/libpfm@4.11.0?download_url=https:%2F%2Fsourceforge.net%2Fprojects%2Fperfmon2%2Ffiles%2Flibpfm4%2Flibpfm-4.11.0.tar.gz%2Fdownload",
		},
		{
			name: "generic fallback uses mirror when it is the only url",
			urls: []string{"https://storage.googleapis.com/grpc-bazel-mirror/sourceforge.net/projects/perfmon2/files/libpfm4/libpfm-4.11.0.tar.gz"},
			want: "pkg:generic/libpfm@4.11.0?download_url=https:%2F%2Fstorage.googleapis.com%2Fgrpc-bazel-mirror%2Fsourceforge.net%2Fprojects%2Fperfmon2%2Ffiles%2Flibpfm4%2Flibpfm-4.11.0.tar.gz",
		},
		{
			name:    "no usable url",
			urls:    []string{"https://example.com/"},
			wantErr: true,
		},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			got, err := processUrls(tc.urls)
			if tc.wantErr {
				if err == nil {
					t.Fatalf("processUrls(%v) = %q, want error", tc.urls, got)
				}
				return
			}
			if err != nil {
				t.Fatalf("processUrls(%v) returned error: %v", tc.urls, err)
			}
			if got != tc.want {
				t.Errorf("processUrls(%v):\ngot  %s\nwant %s", tc.urls, got, tc.want)
			}
		})
	}
}

// function variable for dynamic binding
var getDynamicCommitRepoName func() string

// only alteration to real runner here is forcing the working directory to be the path for the test data directory
var fakeHashToVersionRunner commandRunner = func(_, name string, args ...string) ([]byte, []byte, error) {
	testDataPath := getTestDataPath()
	if args[0] != "clone" {
		testDataPath = filepath.Join(testDataPath, getDynamicCommitRepoName())
	}
	fmt.Fprintf(os.Stderr, "testDataPath: %s\n", testDataPath)
	cmd := exec.Command(name, args...)
	cmd.Dir = testDataPath
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	stdoutBytes, stderrBytes := stdout.Bytes(), stderr.Bytes()
	return stdoutBytes, stderrBytes, err
}

// This also tests other aspects of version handling
func TestHashToVersion(t *testing.T) {
	// the last of these if for zlib with PURL
	// "pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
	// so it tests whether we're able to recover the version from a Github commit hash
	// and the associated version tag
	// the fourth, for envoy_api, doesn't have a version tag for the commit,
	// hence it should resolve to `*` unless we add additional heuristics for recovering
	// the version (in this case from the MODULE.bazel file)

	var repoUrls []string
	var purlVersions []string
	for _, purl := range expectedPurls {
		urlObject, err := packageurl.FromString(purl)
		if err != nil {
			t.Fatalf("fatal error parsing PURL %s with error:\n%s", purl, err.Error())
		}
		purlVersions = append(purlVersions, urlObject.Version)
		repoUrl, err := getRepoUrl(urlObject)
		if err != nil {
			repoUrls = append(repoUrls, "*")
			continue
		}
		repoUrls = append(repoUrls, repoUrl)
	}

	var foundVersion string
	var err error
	for i := range len(expectedVersions) {
		if match := hashPattern.MatchString(purlVersions[i]); match {
			getDynamicCommitRepoName = func() string { return commitRepoNames[i] }
			// passing expectedPurls[i] doesn't quite match the intended way of calling this
			// but is fine for testing
			foundVersion, err = hashToVersion(purlVersions[i], repoUrls[i], fakeHashToVersionRunner, expectedPurls[i])
			if err != nil {
				foundVersion = "*"
			}
		} else {
			foundVersion = purlVersions[i]

		}
		foundVersion = versionPrefix.ReplaceAllString(foundVersion, "${1}")
		if foundVersion != expectedVersions[i] {
			t.Errorf("error processing versions for PURL %s, expected %s, got %s", expectedPurls[i], expectedVersions[i], foundVersion)
		}

	}
}

var fakeCompleteMetadataRunner commandRunner = func(dir, name string, args ...string) ([]byte, []byte, error) {
	if name == "bazel" {
		return fakeShowRepoRunner(dir, name, args...)
	} else if name == "git" {
		return fakeHashToVersionRunner(dir, name, args...)
	}
	return []byte(""), []byte(""), errors.New("fakeCompleteMetadataRunner called with unexpected command name: " + name)
}

func TestCompleteDepMetadata(t *testing.T) {
	depMap := map[string]sbomgen.SbomDep{}
	addBazelGraph(depMap, fakeBazelOrGitRunner)

	depKeys := slices.Sorted(maps.Keys(depMap))
	if len(depKeys) != len(expectedCompleteDeps) {
		t.Fatalf("got %d bazel deps, expected %d", len(depKeys), len(expectedCompleteDeps))
	}
	for i, k := range depKeys {
		dep := depMap[k]
		getDynamicKey = func() string { return dep.Key }
		getDynamicCommitRepoName = func() string { return commitRepoNames[i] }
		completeDepMetadata(&dep, fakeCompleteMetadataRunner)
		depMap[k] = dep
		if !sbomDepEqual(dep, expectedCompleteDeps[i]) {
			t.Errorf("%s:\nexpected:\n%+v\ngot:\n%+v\n", k, expectedCompleteDeps[i], dep)
		}
	}
}

// tests for pip-managed dependencies

func TestAddPipDeps(t *testing.T) {
	depMap := map[string]sbomgen.SbomDep{}
	rootDep := sbomgen.SbomDep{}
	addPipDeps(depMap, filepath.Join(getTestDataPath(), "fixture-requirements.bazel.lock"), &rootDep)
	pipDeps := getSortedDepSlice(depMap)
	if len(pipDeps) != len(expectedPipThinSboms) {
		t.Fatalf("got %d pip deps, expected %d", len(pipDeps), len(expectedPipThinSboms))
	}
	for i, dep := range pipDeps {
		if !sbomDepEqual(dep, expectedPipThinSboms[i]) {
			t.Errorf("%s:\nexpected:\n%+v\ngot:\n%+v\n", dep.Key, expectedPipThinSboms[i], dep)
		}
	}
	// Direct dependencies (`-r` entries in the lock file, single-line and
	// multi-line `# via` forms) are attached to the root, in file order.
	if !slices.Equal(rootDep.DependsOn, expectedPipRootDependsOn) {
		t.Errorf("root DependsOn:\nexpected %v\ngot      %v", expectedPipRootDependsOn, rootDep.DependsOn)
	}
}

var fakeCompleteMetadataPipRunner commandRunner = func(_, _ string, _ ...string) ([]byte, []byte, error) {
	panic("this should never get called")
}

func TestPipCompleteDepMetadata(t *testing.T) {
	depMap := map[string]sbomgen.SbomDep{}
	rootDep := sbomgen.SbomDep{}
	addPipDeps(depMap, filepath.Join(getTestDataPath(), "fixture-requirements.bazel.lock"), &rootDep)
	pipDeps := getSortedDepSlice(depMap)
	if len(pipDeps) != len(expectedPipSboms) {
		t.Fatalf("got %d pip deps, expected %d", len(pipDeps), len(expectedPipSboms))
	}
	for i, dep := range pipDeps {
		completeDepMetadata(&dep, fakeCompleteMetadataPipRunner)
		if !sbomDepEqual(dep, expectedPipSboms[i]) {
			t.Errorf("%s:\nexpected:\n%+v\ngot:\n%+v\n", dep.Key, expectedPipSboms[i], dep)
		}
	}
}

// embedded test fixtures for bazel dependencies
var (
	expectedGraphDeps = []sbomgen.SbomDep{
		{Key: "abseil-cpp@20260526.0", Name: "abseil-cpp", Version: "20260526.0", ApparentName: "com_google_absl", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0", "rules_cc@0.2.22",
		}},
		{Key: "aspect_bazel_lib@2.22.5", Name: "aspect_bazel_lib", Version: "2.22.5", ApparentName: "aspect_bazel_lib", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0", "jq.bzl@0.1.0", "tar.bzl@0.5.1",
		}},
		{Key: "bazel_skylib@1.9.0", Name: "bazel_skylib", Version: "1.9.0", ApparentName: "bazel_skylib", DependsOn: []string{
			"platforms@1.1.0", "rules_license@1.0.0",
		}},
		{Key: "envoy_api@0.0.0-20260901-005c18a.bcr.1", Name: "envoy_api", Version: "0.0.0-20260901-005c18a.bcr.1", ApparentName: "envoy_api", DependsOn: []string{
			"abseil-cpp@20260526.0", "bazel_skylib@1.9.0", "re2@_", "rules_cc@0.2.22", "aspect_bazel_lib@2.22.5",
		}},
		{Key: "gawk@5.3.2.bcr.1", Name: "gawk", Version: "5.3.2.bcr.1", ApparentName: "gawk", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0", "rules_cc@0.2.22",
		}},
		{Key: "jq.bzl@0.1.0", Name: "jq.bzl", Version: "0.1.0", ApparentName: "jq.bzl", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0",
		}},
		{Key: "platforms@1.1.0", Name: "platforms", Version: "1.1.0", ApparentName: "platforms", DependsOn: []string{
			"rules_license@1.0.0",
		}},
		{Key: "re2@_", Name: "re2", Version: "", ApparentName: "com_googlesource_code_re2", DependsOn: []string{
			"platforms@1.1.0", "rules_cc@0.2.22",
		}},
		{Key: "rules_cc@0.2.22", Name: "rules_cc", Version: "0.2.22", ApparentName: "rules_cc", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0",
		}},
		{Key: "rules_license@1.0.0", Name: "rules_license", Version: "1.0.0", ApparentName: "rules_license"},
		{Key: "tar.bzl@0.5.1", Name: "tar.bzl", Version: "0.5.1", ApparentName: "tar.bzl", DependsOn: []string{
			"bazel_skylib@1.9.0", "platforms@1.1.0", "gawk@5.3.2.bcr.1",
		}},
		{Key: "zlib@_", Name: "zlib", Version: "1.3.1.bcr.5", ApparentName: "zlib", DependsOn: []string{
			"platforms@1.1.0", "rules_cc@0.2.22", "rules_license@1.0.0",
		}},
	}

	expectedPurls = []string{
		"pkg:github/abseil/abseil-cpp@20260526.0",
		"pkg:github/bazel-contrib/bazel-lib@v2.22.5",
		"pkg:github/bazelbuild/bazel-skylib@1.9.0",
		"pkg:github/envoyproxy/data-plane-api@005c18a923f166a793a1c227171398dab883cc5d",
		"pkg:generic/gawk@5.3.2?download_url=https:%2F%2Fftp.gnu.org%2Fgnu%2Fgawk%2Fgawk-5.3.2.tar.xz",
		"pkg:github/bazel-contrib/jq.bzl@v0.1.0",
		"pkg:github/bazelbuild/platforms@1.1.0",
		"pkg:github/google/re2@2022-04-01",
		"pkg:github/bazelbuild/rules_cc@0.2.22",
		"pkg:github/bazelbuild/rules_license@1.0.0",
		"pkg:github/bazel-contrib/tar.bzl@v0.5.1",
		"pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
	}

	expectedVersions = []string{
		"20260526.0",
		"2.22.5",
		"1.9.0",
		"*",
		"5.3.2",
		"0.1.0",
		"1.1.0",
		"2022-04-01",
		"0.2.22",
		"1.0.0",
		"0.5.1",
		"1.3.1",
	}

	// these are shallow copies (deep enough to find version, where applicable)
	// to save on space
	commitRepoNames = []string{
		"fixture-abseil-cpp.git",
		"fixture-bazel-lib.git",
		"fixture-bazel-skylib.git",
		"fixture-data-plane-api.git",
		"fixture-gawk.git", // this directory doesn't need to exist
		"fixture-jq.bzl.git",
		"fixture-platforms.git",
		"fixture-re2.git",
		"fixture-rules_cc.git",
		"fixture-rules_license.git",
		"fixture-tar.bzl.git",
		"fixture-zlib.git",
	}

	expectedCompleteDeps = []sbomgen.SbomDep{
		{
			Key:          "abseil-cpp@20260526.0",
			Name:         "abseil-cpp",
			Version:      "20260526.0",
			ApparentName: "com_google_absl",
			DependsOn:    []string{"bazel_skylib@1.9.0", "platforms@1.1.0", "rules_cc@0.2.22"},
			Cpe:          fmt.Sprintf("cpe:%s:a:abseil:common_libraries:20260526.0:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/abseil/abseil-cpp/releases/download/20260526.0/abseil-cpp-20260526.0.tar.gz", "", "sha256-6e1aee535473414164bf83e4ebc40240dec71a4701f8a642d906e95bea1aea0c"),
			},
			Purl:       "pkg:github/abseil/abseil-cpp@20260526.0",
			BomRef:     "abseil-cpp@20260526.0",
			Type:       "library",
			Hash:       []string{"sha256-6e1aee535473414164bf83e4ebc40240dec71a4701f8a642d906e95bea1aea0c"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "aspect_bazel_lib@2.22.5",
			Name:         "aspect_bazel_lib",
			Version:      "2.22.5",
			ApparentName: "aspect_bazel_lib",
			DependsOn:    []string{"bazel_skylib@1.9.0", "platforms@1.1.0", "jq.bzl@0.1.0", "tar.bzl@0.5.1"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:bazel-lib:2.22.5:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazel-contrib/bazel-lib/releases/download/v2.22.5/bazel-lib-v2.22.5.tar.gz", "", "sha256-94e192033ca8027f26de71c9000a67ef9c73695c2b88e2c559045170917ead0c"),
			},
			Purl:       "pkg:github/bazel-contrib/bazel-lib@v2.22.5",
			BomRef:     "aspect_bazel_lib@2.22.5",
			Type:       "library",
			Hash:       []string{"sha256-94e192033ca8027f26de71c9000a67ef9c73695c2b88e2c559045170917ead0c"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "bazel_skylib@1.9.0",
			Name:         "bazel_skylib",
			Version:      "1.9.0",
			ApparentName: "bazel_skylib",
			DependsOn:    []string{"platforms@1.1.0", "rules_license@1.0.0"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:bazel-skylib:1.9.0:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazelbuild/bazel-skylib/releases/download/1.9.0/bazel-skylib-1.9.0.tar.gz", "", "sha256-3b5b49006181f5f8ff626ef8ddceaa95e9bb8ad294f7b5d7b11ea9f7ddaf8c59"),
			},
			Purl:       "pkg:github/bazelbuild/bazel-skylib@1.9.0",
			BomRef:     "bazel_skylib@1.9.0",
			Type:       "library",
			Hash:       []string{"sha256-3b5b49006181f5f8ff626ef8ddceaa95e9bb8ad294f7b5d7b11ea9f7ddaf8c59"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:             "envoy_api@0.0.0-20260901-005c18a.bcr.1",
			Name:            "envoy_api",
			Version:         "0.0.0-20260901-005c18a.bcr.1",
			InferredVersion: "*",
			ApparentName:    "envoy_api",
			DependsOn:       []string{"abseil-cpp@20260526.0", "bazel_skylib@1.9.0", "re2@_", "rules_cc@0.2.22", "aspect_bazel_lib@2.22.5"},
			FakeCpe:         fmt.Sprintf("cpe:%s:a:envoyproxy:data-plane-api:*:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/envoyproxy/data-plane-api/archive/005c18a923f166a793a1c227171398dab883cc5d.tar.gz", "", "sha256-40ba505a3c8e0d56f10ad5b95c05d54138228ff521cff22393276bb67188dfc3"),
			},
			Purl:       "pkg:github/envoyproxy/data-plane-api@005c18a923f166a793a1c227171398dab883cc5d",
			BomRef:     "envoy_api@0.0.0-20260901-005c18a.bcr.1",
			Type:       "library",
			Hash:       []string{"sha256-40ba505a3c8e0d56f10ad5b95c05d54138228ff521cff22393276bb67188dfc3"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:             "gawk@5.3.2.bcr.1",
			Name:            "gawk",
			Version:         "5.3.2.bcr.1",
			InferredVersion: "5.3.2",
			ApparentName:    "gawk",
			DependsOn:       []string{"bazel_skylib@1.9.0", "platforms@1.1.0", "rules_cc@0.2.22"},
			Cpe:             fmt.Sprintf("cpe:%s:a:fossies:gawk:5.3.2:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://ftp.gnu.org/gnu/gawk/gawk-5.3.2.tar.xz", "", "sha256-f8c3486509de705192138b00ef2c00bbbdd0e84c30d5c07d23fc73a9dc4cc9cc"),
			},
			Purl:       "pkg:generic/gawk@5.3.2?download_url=https:%2F%2Fftp.gnu.org%2Fgnu%2Fgawk%2Fgawk-5.3.2.tar.xz",
			BomRef:     "gawk@5.3.2.bcr.1",
			Type:       "library",
			Hash:       []string{"sha256-f8c3486509de705192138b00ef2c00bbbdd0e84c30d5c07d23fc73a9dc4cc9cc"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "jq.bzl@0.1.0",
			Name:         "jq.bzl",
			Version:      "0.1.0",
			ApparentName: "jq.bzl",
			DependsOn:    []string{"bazel_skylib@1.9.0", "platforms@1.1.0"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:jq.bzl:0.1.0:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazel-contrib/jq.bzl/releases/download/v0.1.0/jq.bzl-v0.1.0.tar.gz", "", "sha256-7b63435aa19cc6a0cfd1a82fbdf2c7a2f0a94db1a79ff7a4469ffa94286261ab"),
			},
			Purl:       "pkg:github/bazel-contrib/jq.bzl@v0.1.0",
			BomRef:     "jq.bzl@0.1.0",
			Type:       "library",
			Hash:       []string{"sha256-7b63435aa19cc6a0cfd1a82fbdf2c7a2f0a94db1a79ff7a4469ffa94286261ab"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "platforms@1.1.0",
			Name:         "platforms",
			Version:      "1.1.0",
			ApparentName: "platforms",
			DependsOn:    []string{"rules_license@1.0.0"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:platforms:1.1.0:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazelbuild/platforms/releases/download/1.1.0/platforms-1.1.0.tar.gz", "", "sha256-dbad4a23abcca6171e47b79edc53bd6a41067a3b75f9e8b104656b459ff25046"),
			},
			Purl:       "pkg:github/bazelbuild/platforms@1.1.0",
			BomRef:     "platforms@1.1.0",
			Type:       "library",
			Hash:       []string{"sha256-dbad4a23abcca6171e47b79edc53bd6a41067a3b75f9e8b104656b459ff25046"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:             "re2@_",
			Name:            "re2",
			InferredVersion: "2022-04-01",
			ApparentName:    "com_googlesource_code_re2",
			DependsOn:       []string{"platforms@1.1.0", "rules_cc@0.2.22"},
			FakeCpe:         fmt.Sprintf("cpe:%s:a:google:re2:2022-04-01:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://storage.googleapis.com/grpc-bazel-mirror/github.com/google/re2/archive/2022-04-01.tar.gz", "mirror of https://github.com/google/re2/archive/2022-04-01.tar.gz", "sha256-1ae8ccfdb1066a731bba6ee0881baad5efd2cd661acd9569b689f2586e1a50e9"),
				sourceDistRef("https://github.com/google/re2/archive/2022-04-01.tar.gz", "", "sha256-1ae8ccfdb1066a731bba6ee0881baad5efd2cd661acd9569b689f2586e1a50e9"),
			},
			Purl:       "pkg:github/google/re2@2022-04-01",
			BomRef:     "re2@_",
			Type:       "library",
			Hash:       []string{"sha256-1ae8ccfdb1066a731bba6ee0881baad5efd2cd661acd9569b689f2586e1a50e9"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "rules_cc@0.2.22",
			Name:         "rules_cc",
			Version:      "0.2.22",
			ApparentName: "rules_cc",
			DependsOn:    []string{"bazel_skylib@1.9.0", "platforms@1.1.0"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:rules_cc:0.2.22:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazelbuild/rules_cc/releases/download/0.2.22/rules_cc-0.2.22.tar.gz", "", "sha256-81c10a95a5c22d838276ee90d712635d6042419fdfca5ef88328226b6321e53b"),
			},
			Purl:       "pkg:github/bazelbuild/rules_cc@0.2.22",
			BomRef:     "rules_cc@0.2.22",
			Type:       "library",
			Hash:       []string{"sha256-81c10a95a5c22d838276ee90d712635d6042419fdfca5ef88328226b6321e53b"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "rules_license@1.0.0",
			Name:         "rules_license",
			Version:      "1.0.0",
			ApparentName: "rules_license",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:rules_license:1.0.0:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazelbuild/rules_license/releases/download/1.0.0/rules_license-1.0.0.tar.gz", "", "sha256-26d4021f6898e23b82ef953078389dd49ac2b5618ac564ade4ef87cced147b38"),
			},
			Purl:       "pkg:github/bazelbuild/rules_license@1.0.0",
			BomRef:     "rules_license@1.0.0",
			Type:       "library",
			Hash:       []string{"sha256-26d4021f6898e23b82ef953078389dd49ac2b5618ac564ade4ef87cced147b38"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:          "tar.bzl@0.5.1",
			Name:         "tar.bzl",
			Version:      "0.5.1",
			ApparentName: "tar.bzl",
			DependsOn:    []string{"bazel_skylib@1.9.0", "platforms@1.1.0", "gawk@5.3.2.bcr.1"},
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:tar.bzl:0.5.1:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://github.com/bazel-contrib/tar.bzl/releases/download/v0.5.1/tar.bzl-v0.5.1.tar.gz", "", "sha256-b47e3c83a0c1440ce335aa1ae18753da6eb7cd551d4946fa303de2abde07e20b"),
			},
			Purl:       "pkg:github/bazel-contrib/tar.bzl@v0.5.1",
			BomRef:     "tar.bzl@0.5.1",
			Type:       "library",
			Hash:       []string{"sha256-b47e3c83a0c1440ce335aa1ae18753da6eb7cd551d4946fa303de2abde07e20b"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},
		{
			Key:             "zlib@_",
			Name:            "zlib",
			Version:         "1.3.1.bcr.5",
			InferredVersion: "1.3.1",
			ApparentName:    "zlib",
			DependsOn:       []string{"platforms@1.1.0", "rules_cc@0.2.22", "rules_license@1.0.0"},
			Cpe:             fmt.Sprintf("cpe:%s:a:zlib:zlib:1.3.1:*:*:*:*:*:*:*", cpeVersion),
			ExternalReferences: []sbomgen.SbomExternalRef{
				sourceDistRef("https://storage.googleapis.com/grpc-bazel-mirror/github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz", "mirror of https://github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz", "sha256-da8937719bb6e9600a671f320934c0db3b8020c9c30fecda60b5a5ebdc9a1ea0"),
				sourceDistRef("https://github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz", "", "sha256-da8937719bb6e9600a671f320934c0db3b8020c9c30fecda60b5a5ebdc9a1ea0"),
			},
			Purl:       "pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
			BomRef:     "zlib@_",
			Type:       "library",
			Hash:       []string{"sha256-da8937719bb6e9600a671f320934c0db3b8020c9c30fecda60b5a5ebdc9a1ea0"},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: "http_archive"}},
		},

		// Key             string
		// Name            string
		// Version         string // version from the bazel graph
		// InferredVersion string // preferred over Version for CPE
		// ApparentName    string
		// BomRef          string
		// Cpe             string
		// FakeCpe         string
		// Description     string
		// Licenses        []string
		// ExternalReferences []sbomgen.SbomExternalRef
		// Purl            string
		// Type            string
	}
)

// embedded test fixtures for pip dependencies

var (
	// Direct dependencies of the root, in lock-file order: absl-py, pyyaml and
	// twisted use the single-line `# via -r ...` form; typing-extensions and
	// setuptools use the multi-line form with `-r` before a parent package.
	expectedPipRootDependsOn = []string{
		"pypi:absl-py@2.1.0",
		"pypi:pyyaml@6.0.3",
		"pypi:twisted@24.11.0",
		"pypi:typing-extensions@4.12.2",
		"pypi:setuptools@77.0.1",
	}

	expectedPipThinSboms = []sbomgen.SbomDep{
		sbomgen.SbomDep{Key: "pypi:absl-py@2.1.0",
			Name:    "absl-py",
			Version: "2.1.0",
			Hash: []string{
				"sha256-526a04eadab8b4ee719ce68f204172ead1027549089702d99b9059f129ff1308",
				"sha256-7820790efbb316739cde8b4e19357243fc3608a152024288513dd968d7d959ff",
			},
		},
		sbomgen.SbomDep{Key: "pypi:attrs@25.1.0",
			Name:    "attrs",
			Version: "25.1.0",
			Hash: []string{
				"sha256-1c97078a80c814273a76b2a298a932eb681c87415c11dee0a6921de7f1b02c3e",
				"sha256-c75a69e28a550a7e93789579c22aa26b0f5b83b75dc4e08fe092980051e1090a",
			},
		},
		sbomgen.SbomDep{Key: "pypi:automat@24.8.1",
			Name:    "automat",
			Version: "24.8.1",
			Hash: []string{
				"sha256-b34227cf63f6325b8ad2399ede780675083e439b20c323d376373d8ee6306d88",
				"sha256-bf029a7bc3da1e2c24da2343e7598affaa9f10bf0ab63ff808566ce90551e02a",
			},
		},
		sbomgen.SbomDep{Key: "pypi:certifi@2025.1.31",
			Name:    "certifi",
			Version: "2025.1.31",
			Hash: []string{
				"sha256-3d5da6925056f6f18f119200434a4780a94263f10d1c21d032a6f6b2baa20651",
				"sha256-ca78db4565a652026a4db2bcdf68f2fb589ea80d0be70e03929ed730746b84fe",
			},
		},
		sbomgen.SbomDep{Key: "pypi:incremental@24.7.2",
			Name:      "incremental",
			Version:   "24.7.2",
			DependsOn: []string{"pypi:setuptools@77.0.1"},
			Hash: []string{
				"sha256-8cb2c3431530bec48ad70513931a760f446ad6c25e8333ca5d95e24b0ed7b8fe",
				"sha256-fb4f1d47ee60efe87d4f6f0ebb5f70b9760db2b2574c59c8e8912be4ebd464c9",
			},
		},
		sbomgen.SbomDep{Key: "pypi:pyyaml@6.0.3",
			Name:    "pyyaml",
			Version: "6.0.3",
			Hash: []string{
				"sha256-00c4bdeba853cc34e7dd471f16b4114f4162dc03e6b7afcc2128711f0eca823c",
				"sha256-0150219816b6a1fa26fb4699fb7daa9caf09eb1999f3b70fb6e786805e80375a",
			},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:pip:marker", Value: "python_version < \"3.15\""}}},
		sbomgen.SbomDep{Key: "pypi:setuptools@77.0.1",
			Name:    "setuptools",
			Version: "77.0.1",
			Hash: []string{
				"sha256-81a234dff81a82bb52e522c8aef145d0dd4de1fd6de4d3b196d0f77dc2fded26",
				"sha256-a1246a1b4178c66d7cf50c9fc6d530fac3f89bc284cf803c7fa878c41b1a03b2",
			},
		},
		sbomgen.SbomDep{Key: "pypi:twisted@24.11.0",
			Name:      "twisted",
			Version:   "24.11.0",
			DependsOn: []string{"pypi:attrs@25.1.0", "pypi:automat@24.8.1", "pypi:incremental@24.7.2", "pypi:typing-extensions@4.12.2"},
			Hash: []string{
				"sha256-695d0556d5ec579dcc464d2856b634880ed1319f45b10d19043f2b57eb0115b5",
				"sha256-fe403076c71f04d5d2d789a755b687c5637ec3bcd3b2b8252d76f2ba65f54261",
			},
		},
		sbomgen.SbomDep{Key: "pypi:typing-extensions@4.12.2",
			Name:    "typing-extensions",
			Version: "4.12.2",
			Hash: []string{
				"sha256-04e5ca0351e0f3f85c6853954072df659d0d13fac324d0072316b67d7794700d",
				"sha256-1a7ead55c7e559dd4dee8856e3a88b41225abfe1ce8df57b7c13915fe121ffb8",
			},
		},
	}

	expectedPipSboms = []sbomgen.SbomDep{
		sbomgen.SbomDep{Key: "pypi:absl-py@2.1.0",
			Name:    "absl-py",
			Version: "2.1.0",
			Purl:    "pkg:pypi/absl-py@2.1.0",
			BomRef:  "pypi:absl-py@2.1.0",
			FakeCpe: fmt.Sprintf("cpe:%s:a:abseil:abseil-py:2.1.0:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-526a04eadab8b4ee719ce68f204172ead1027549089702d99b9059f129ff1308",
				"sha256-7820790efbb316739cde8b4e19357243fc3608a152024288513dd968d7d959ff",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/absl-py/2.1.0/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-526a04eadab8b4ee719ce68f204172ead1027549089702d99b9059f129ff1308",
					"sha256-7820790efbb316739cde8b4e19357243fc3608a152024288513dd968d7d959ff",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:attrs@25.1.0",
			Name:    "attrs",
			Version: "25.1.0",
			Purl:    "pkg:pypi/attrs@25.1.0",
			BomRef:  "pypi:attrs@25.1.0",
			Cpe:     fmt.Sprintf("cpe:%s:a:attrs_project:attrs:25.1.0:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-1c97078a80c814273a76b2a298a932eb681c87415c11dee0a6921de7f1b02c3e",
				"sha256-c75a69e28a550a7e93789579c22aa26b0f5b83b75dc4e08fe092980051e1090a",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/attrs/25.1.0/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-1c97078a80c814273a76b2a298a932eb681c87415c11dee0a6921de7f1b02c3e",
					"sha256-c75a69e28a550a7e93789579c22aa26b0f5b83b75dc4e08fe092980051e1090a",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:automat@24.8.1",
			Name:    "automat",
			Version: "24.8.1",
			Purl:    "pkg:pypi/automat@24.8.1",
			BomRef:  "pypi:automat@24.8.1",
			FakeCpe: fmt.Sprintf("cpe:%s:a:glyph:automat:24.8.1:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-b34227cf63f6325b8ad2399ede780675083e439b20c323d376373d8ee6306d88",
				"sha256-bf029a7bc3da1e2c24da2343e7598affaa9f10bf0ab63ff808566ce90551e02a",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/automat/24.8.1/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-b34227cf63f6325b8ad2399ede780675083e439b20c323d376373d8ee6306d88",
					"sha256-bf029a7bc3da1e2c24da2343e7598affaa9f10bf0ab63ff808566ce90551e02a",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:certifi@2025.1.31",
			Name:    "certifi",
			Version: "2025.1.31",
			Purl:    "pkg:pypi/certifi@2025.1.31",
			BomRef:  "pypi:certifi@2025.1.31",
			Cpe:     fmt.Sprintf("cpe:%s:a:certifi:certifi:2025.1.31:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-3d5da6925056f6f18f119200434a4780a94263f10d1c21d032a6f6b2baa20651",
				"sha256-ca78db4565a652026a4db2bcdf68f2fb589ea80d0be70e03929ed730746b84fe",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/certifi/2025.1.31/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-3d5da6925056f6f18f119200434a4780a94263f10d1c21d032a6f6b2baa20651",
					"sha256-ca78db4565a652026a4db2bcdf68f2fb589ea80d0be70e03929ed730746b84fe",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:incremental@24.7.2",
			Name:      "incremental",
			Version:   "24.7.2",
			DependsOn: []string{"pypi:setuptools@77.0.1"},
			Purl:      "pkg:pypi/incremental@24.7.2",
			BomRef:    "pypi:incremental@24.7.2",
			FakeCpe:   fmt.Sprintf("cpe:%s:a:twisted:incremental:24.7.2:*:*:*:*:*:*:*", cpeVersion),
			Type:      "library",
			Hash: []string{
				"sha256-8cb2c3431530bec48ad70513931a760f446ad6c25e8333ca5d95e24b0ed7b8fe",
				"sha256-fb4f1d47ee60efe87d4f6f0ebb5f70b9760db2b2574c59c8e8912be4ebd464c9",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/incremental/24.7.2/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-8cb2c3431530bec48ad70513931a760f446ad6c25e8333ca5d95e24b0ed7b8fe",
					"sha256-fb4f1d47ee60efe87d4f6f0ebb5f70b9760db2b2574c59c8e8912be4ebd464c9",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:pyyaml@6.0.3",
			Name:    "pyyaml",
			Version: "6.0.3",
			Purl:    "pkg:pypi/pyyaml@6.0.3",
			BomRef:  "pypi:pyyaml@6.0.3",
			Cpe:     fmt.Sprintf("cpe:%s:a:pyyaml:pyyaml:6.0.3:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-00c4bdeba853cc34e7dd471f16b4114f4162dc03e6b7afcc2128711f0eca823c",
				"sha256-0150219816b6a1fa26fb4699fb7daa9caf09eb1999f3b70fb6e786805e80375a",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/pyyaml/6.0.3/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-00c4bdeba853cc34e7dd471f16b4114f4162dc03e6b7afcc2128711f0eca823c",
					"sha256-0150219816b6a1fa26fb4699fb7daa9caf09eb1999f3b70fb6e786805e80375a",
				},
			}},
			Properties: []sbomgen.SbomProperty{{Name: "grpc:pip:marker", Value: "python_version < \"3.15\""}},
		},
		sbomgen.SbomDep{Key: "pypi:setuptools@77.0.1",
			Name:    "setuptools",
			Version: "77.0.1",
			Purl:    "pkg:pypi/setuptools@77.0.1",
			BomRef:  "pypi:setuptools@77.0.1",
			Cpe:     fmt.Sprintf("cpe:%s:a:python:setuptools:77.0.1:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-81a234dff81a82bb52e522c8aef145d0dd4de1fd6de4d3b196d0f77dc2fded26",
				"sha256-a1246a1b4178c66d7cf50c9fc6d530fac3f89bc284cf803c7fa878c41b1a03b2",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/setuptools/77.0.1/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-81a234dff81a82bb52e522c8aef145d0dd4de1fd6de4d3b196d0f77dc2fded26",
					"sha256-a1246a1b4178c66d7cf50c9fc6d530fac3f89bc284cf803c7fa878c41b1a03b2",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:twisted@24.11.0",
			Name:      "twisted",
			Version:   "24.11.0",
			DependsOn: []string{"pypi:attrs@25.1.0", "pypi:automat@24.8.1", "pypi:incremental@24.7.2", "pypi:typing-extensions@4.12.2"},
			Purl:      "pkg:pypi/twisted@24.11.0",
			BomRef:    "pypi:twisted@24.11.0",
			Cpe:       fmt.Sprintf("cpe:%s:a:twisted:twisted:24.11.0:*:*:*:*:*:*:*", cpeVersion),
			Type:      "library",
			Hash: []string{
				"sha256-695d0556d5ec579dcc464d2856b634880ed1319f45b10d19043f2b57eb0115b5",
				"sha256-fe403076c71f04d5d2d789a755b687c5637ec3bcd3b2b8252d76f2ba65f54261",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/twisted/24.11.0/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-695d0556d5ec579dcc464d2856b634880ed1319f45b10d19043f2b57eb0115b5",
					"sha256-fe403076c71f04d5d2d789a755b687c5637ec3bcd3b2b8252d76f2ba65f54261",
				},
			}},
		},
		sbomgen.SbomDep{Key: "pypi:typing-extensions@4.12.2",
			Name:    "typing-extensions",
			Version: "4.12.2",
			Purl:    "pkg:pypi/typing-extensions@4.12.2",
			BomRef:  "pypi:typing-extensions@4.12.2",
			FakeCpe: fmt.Sprintf("cpe:%s:a:python:typing-extensions:4.12.2:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library",
			Hash: []string{
				"sha256-04e5ca0351e0f3f85c6853954072df659d0d13fac324d0072316b67d7794700d",
				"sha256-1a7ead55c7e559dd4dee8856e3a88b41225abfe1ce8df57b7c13915fe121ffb8",
			},
			ExternalReferences: []sbomgen.SbomExternalRef{{
				Url:     "https://pypi.org/project/typing-extensions/4.12.2/",
				Type:    "distribution",
				Comment: "hashes are the pinned hashes from pip-compile",
				Hashes: []string{
					"sha256-04e5ca0351e0f3f85c6853954072df659d0d13fac324d0072316b67d7794700d",
					"sha256-1a7ead55c7e559dd4dee8856e3a88b41225abfe1ce8df57b7c13915fe121ffb8",
				},
			}},
		},
	}
)
