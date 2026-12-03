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
	"testing"

	"github.com/package-url/packageurl-go"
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

func sbomPropertyEqual(a, b sbomProperty) bool {
	return a.Name == b.Name && a.Value == b.Value
}

func sbomDepEqual(a, b sbomDep) bool {
	return a.Key == b.Key &&
		a.Name == b.Name &&
		a.Version == b.Version &&
		a.ApparentName == b.ApparentName &&
		a.BomRef == b.BomRef &&
		a.Cpe == b.Cpe &&
		a.Purl == b.Purl &&
		a.Type == b.Type &&
		slices.Equal(a.Licenses, b.Licenses) &&
		slices.EqualFunc(a.Properties, b.Properties, sbomPropertyEqual)
}

func getSortedDepSlice(depMap map[string]sbomDep) []sbomDep {
	depKeys := slices.Sorted(maps.Keys(depMap))
	var graphDeps []sbomDep
	for _, dep := range depKeys {
		graphDeps = append(graphDeps, depMap[dep])
	}
	return graphDeps

}

// these tests apply only to bazel-managed dependencies

func TestDfsBazelGraph(t *testing.T) {
	depRoot, err := getBazelDepGraphData()
	if err != nil {
		t.Error("unable to fetch bazel dependency graph data from bazel_mod_graph.json")
	}
	depMap := map[string]sbomDep{}
	dfsBazelGraph(*depRoot, depMap)

	bazelDeps := getSortedDepSlice(depMap)

	if !slices.EqualFunc(bazelDeps, expectedGraphDeps, sbomDepEqual) {
		errorMsg := "Error constructing dependency graph from `bazel mod graph --output json`\n\n" +
			fmt.Sprintf("    actual dependencies:\n%v\n\n    expected dependencies:\n%v", bazelDeps, expectedGraphDeps)
		t.Error(errorMsg)
	}
}

// type commandRunner func(dir, name string, args ...string) (stdout, stderr []byte, err error)
var fakeBazelRunner commandRunner = func(_, _ string, _ ...string) (stdout, stderr []byte, err error) {
	jsonFilePath := getJsonFilePath()

	jsonBytes, err := os.ReadFile(jsonFilePath)
	if err != nil {
		return jsonBytes, []byte{}, err
	}
	stderrFilePath := filepath.Clean(filepath.Join(filepath.Dir(jsonFilePath), "bazel_mod_graph_error.txt"))
	stderrBytes, err := os.ReadFile(stderrFilePath)
	return jsonBytes, stderrBytes, err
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
	depMap := map[string]sbomDep{}
	addBazelGraph(depMap, fakeBazelRunner)

	bazelDeps := getSortedDepSlice(depMap)

	if !slices.EqualFunc(bazelDeps, expectedGraphDeps, sbomDepEqual) {
		errorMsg := "Error constructing dependency graph from `bazel mod graph --output json`\n\n" +
			fmt.Sprintf("actual dependencies:\n%v\n\nexpected dependencies:\n%v", bazelDeps, expectedGraphDeps)
		t.Error(errorMsg)
	}
}

func TestGetPurl(t *testing.T) {
	depMap := map[string]sbomDep{}
	addBazelGraph(depMap, fakeBazelRunner)

	bazelDeps := getSortedDepSlice(depMap)
	for i, dep := range bazelDeps {
		// dynamically bind getDynamicKey so fakeShowRepoRunner can access dep.Key
		getDynamicKey = func() string { return dep.Key }
		completeDepMetadata(&dep, fakeShowRepoRunner)
		if expectedPurls[i] != dep.Purl {
			t.Errorf("unexpected PURL generated:\n\ngenerated PURL:\n%s\n\nexpected PURL:\n%s", dep.Purl, expectedPurls[i])
		}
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
			t.Errorf("fatal error parsing PURL %s", purl)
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
	depMap := map[string]sbomDep{}
	addBazelGraph(depMap, fakeBazelRunner)

	depKeys := slices.Sorted(maps.Keys(depMap))
	for i, k := range depKeys {
		dep := depMap[k]
		getDynamicKey = func() string { return dep.Key }
		getDynamicCommitRepoName = func() string { return commitRepoNames[i] }
		completeDepMetadata(&dep, fakeCompleteMetadataRunner)
		depMap[k] = dep
		if !sbomDepEqual(dep, expectedCompleteDeps[i]) {
			t.Errorf("\nexpected:\n%+v\ngot:\n%+v\n", expectedCompleteDeps[i], dep)
		}
	}
}

// tests for pip-managed dependencies

func TestAddPipDeps(t *testing.T) {
	depMap := map[string]sbomDep{}
	addPipDeps(depMap, filepath.Join(getTestDataPath(), "fixture-requirements.bazel.lock"))
	for i, dep := range getSortedDepSlice(depMap) {
		if !sbomDepEqual(dep, expectedPipThinSboms[i]) {
			t.Errorf("\nexpected:\n%+v\ngot:\n%+v\n", expectedPipThinSboms[i], dep)
		}
	}
}

var fakeCompleteMetadataPipRunner commandRunner = func(_, _ string, _ ...string) ([]byte, []byte, error) {
	panic("this should never get called")
}

func TestPipCompleteDepMetadata(t *testing.T) {
	depMap := map[string]sbomDep{}
	addPipDeps(depMap, filepath.Join(getTestDataPath(), "fixture-requirements.bazel.lock"))
	for i, dep := range getSortedDepSlice(depMap) {
		completeDepMetadata(&dep, fakeCompleteMetadataPipRunner)
		if !sbomDepEqual(dep, expectedPipSboms[i]) {
			t.Errorf("\nexpected:\n%+v\ngot:\n%+v\n", expectedPipSboms[i], dep)
		}
	}
}

// embedded test fixtures for bazel dependencies
var (
	expectedGraphDeps = []sbomDep{
		{Key: "abseil-cpp@20260526.0", Name: "abseil-cpp", Version: "20260526.0", ApparentName: "com_google_absl"},
		{Key: "aspect_bazel_lib@2.22.5", Name: "aspect_bazel_lib", Version: "2.22.5", ApparentName: "aspect_bazel_lib"},
		{Key: "bazel_skylib@1.9.0", Name: "bazel_skylib", Version: "1.9.0", ApparentName: "bazel_skylib"},
		{Key: "envoy_api@0.0.0-20260901-005c18a.bcr.1", Name: "envoy_api", Version: "0.0.0-20260901-005c18a.bcr.1", ApparentName: "envoy_api"},
		{Key: "gawk@5.3.2.bcr.1", Name: "gawk", Version: "5.3.2.bcr.1", ApparentName: "gawk"},
		{Key: "jq.bzl@0.1.0", Name: "jq.bzl", Version: "0.1.0", ApparentName: "jq.bzl"},
		{Key: "platforms@1.1.0", Name: "platforms", Version: "1.1.0", ApparentName: "platforms"},
		{Key: "re2@_", Name: "re2", Version: "", ApparentName: "com_googlesource_code_re2"},
		{Key: "rules_cc@0.2.22", Name: "rules_cc", Version: "0.2.22", ApparentName: "rules_cc"},
		{Key: "rules_license@1.0.0", Name: "rules_license", Version: "1.0.0", ApparentName: "rules_license"},
		{Key: "tar.bzl@0.5.1", Name: "tar.bzl", Version: "0.5.1", ApparentName: "tar.bzl"},
		{Key: "zlib@_", Name: "zlib", Version: "1.3.1.bcr.5", ApparentName: "zlib"},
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

	expectedCompleteDeps = []sbomDep{
		{
			Key:          "abseil-cpp@20260526.0",
			Name:         "abseil-cpp",
			Version:      "20260526.0",
			ApparentName: "com_google_absl",
			Cpe:          fmt.Sprintf("cpe:%s:a:abseil:common_libraries:20260526.0:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/abseil/abseil-cpp@20260526.0",
			BomRef:       "pkg:github/abseil/abseil-cpp@20260526.0",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "aspect_bazel_lib@2.22.5",
			Name:         "aspect_bazel_lib",
			Version:      "2.22.5",
			ApparentName: "aspect_bazel_lib",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:bazel-lib:2.22.5:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazel-contrib/bazel-lib@v2.22.5",
			BomRef:       "pkg:github/bazel-contrib/bazel-lib@v2.22.5",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "bazel_skylib@1.9.0",
			Name:         "bazel_skylib",
			Version:      "1.9.0",
			ApparentName: "bazel_skylib",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:bazel-skylib:1.9.0:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazelbuild/bazel-skylib@1.9.0",
			BomRef:       "pkg:github/bazelbuild/bazel-skylib@1.9.0",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:             "envoy_api@0.0.0-20260901-005c18a.bcr.1",
			Name:            "envoy_api",
			Version:         "0.0.0-20260901-005c18a.bcr.1",
			InferredVersion: "*",
			ApparentName:    "envoy_api",
			FakeCpe:         fmt.Sprintf("cpe:%s:a:envoyproxy:data-plane-api:*:*:*:*:*:*:*:*", cpeVersion),
			Purl:            "pkg:github/envoyproxy/data-plane-api@005c18a923f166a793a1c227171398dab883cc5d",
			BomRef:          "pkg:github/envoyproxy/data-plane-api@005c18a923f166a793a1c227171398dab883cc5d",
			Type:            "library",
			Properties:      []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:             "gawk@5.3.2.bcr.1",
			Name:            "gawk",
			Version:         "5.3.2.bcr.1",
			InferredVersion: "5.3.2",
			ApparentName:    "gawk",
			Cpe:             fmt.Sprintf("cpe:%s:a:fossies:gawk:5.3.2:*:*:*:*:*:*:*", cpeVersion),
			Purl:            "pkg:generic/gawk@5.3.2?download_url=https:%2F%2Fftp.gnu.org%2Fgnu%2Fgawk%2Fgawk-5.3.2.tar.xz",
			BomRef:          "pkg:generic/gawk@5.3.2?download_url=https:%2F%2Fftp.gnu.org%2Fgnu%2Fgawk%2Fgawk-5.3.2.tar.xz",
			Type:            "library",
			Properties:      []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "jq.bzl@0.1.0",
			Name:         "jq.bzl",
			Version:      "0.1.0",
			ApparentName: "jq.bzl",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:jq.bzl:0.1.0:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazel-contrib/jq.bzl@v0.1.0",
			BomRef:       "pkg:github/bazel-contrib/jq.bzl@v0.1.0",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "platforms@1.1.0",
			Name:         "platforms",
			Version:      "1.1.0",
			ApparentName: "platforms",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:platforms:1.1.0:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazelbuild/platforms@1.1.0",
			BomRef:       "pkg:github/bazelbuild/platforms@1.1.0",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:             "re2@_",
			Name:            "re2",
			InferredVersion: "2022-04-01",
			ApparentName:    "com_googlesource_code_re2",
			FakeCpe:         fmt.Sprintf("cpe:%s:a:google:re2:2022-04-01:*:*:*:*:*:*:*", cpeVersion),
			Purl:            "pkg:github/google/re2@2022-04-01",
			BomRef:          "pkg:github/google/re2@2022-04-01",
			Type:            "library",
			Properties:      []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "rules_cc@0.2.22",
			Name:         "rules_cc",
			Version:      "0.2.22",
			ApparentName: "rules_cc",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:rules_cc:0.2.22:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazelbuild/rules_cc@0.2.22",
			BomRef:       "pkg:github/bazelbuild/rules_cc@0.2.22",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "rules_license@1.0.0",
			Name:         "rules_license",
			Version:      "1.0.0",
			ApparentName: "rules_license",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazelbuild:rules_license:1.0.0:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazelbuild/rules_license@1.0.0",
			BomRef:       "pkg:github/bazelbuild/rules_license@1.0.0",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:          "tar.bzl@0.5.1",
			Name:         "tar.bzl",
			Version:      "0.5.1",
			ApparentName: "tar.bzl",
			FakeCpe:      fmt.Sprintf("cpe:%s:a:bazel-contrib:tar.bzl:0.5.1:*:*:*:*:*:*:*", cpeVersion),
			Purl:         "pkg:github/bazel-contrib/tar.bzl@v0.5.1",
			BomRef:       "pkg:github/bazel-contrib/tar.bzl@v0.5.1",
			Type:         "library",
			Properties:   []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
		},
		{
			Key:             "zlib@_",
			Name:            "zlib",
			Version:         "1.3.1.bcr.5",
			InferredVersion: "1.3.1",
			ApparentName:    "zlib",
			Cpe:             fmt.Sprintf("cpe:%s:a:zlib:zlib:1.3.1:*:*:*:*:*:*:*", cpeVersion),
			Purl:            "pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
			BomRef:          "pkg:github/madler/zlib@f1f503da85d52e56aae11557b4d79a42bcaa2b86",
			Type:            "library",
			Properties:      []sbomProperty{{"grpc:bazel:repo_rule", "http_archive"}},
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
		// Urls            []string
		// Purl            string
		// Type            string
	}
)

// embedded test fixtures for pip dependencies

var (
	expectedPipDepKeys = []string{
		"pypi:absl-py@2.1.0",
		"pypi:attrs@25.1.0",
		"pypi:automat@24.8.1",
		"pypi:certifi@2025.1.31",
		"pypi:twisted@24.11.0",
	}

	expectedPipPurls = []string{
		"pkg:pypi/absl-py@2.1.0",
		"pkg:pypi/attrs@25.1.0",
		"pkg:pypi/automat@24.8.1",
		"pkg:pypi/certifi@2025.1.31",
		"pkg:pypi/twisted@24.11.0",
	}

	expectedPipThinSboms = []sbomDep{
		sbomDep{Key: "pypi:absl-py@2.1.0", Name: "absl-py", Version: "2.1.0"},
		sbomDep{Key: "pypi:attrs@25.1.0", Name: "attrs", Version: "25.1.0"},
		sbomDep{Key: "pypi:automat@24.8.1", Name: "automat", Version: "24.8.1"},
		sbomDep{Key: "pypi:certifi@2025.1.31", Name: "certifi", Version: "2025.1.31"},
		sbomDep{Key: "pypi:twisted@24.11.0", Name: "twisted", Version: "24.11.0"},
	}

	expectedPipSboms = []sbomDep{
		sbomDep{Key: "pypi:absl-py@2.1.0",
			Name:    "absl-py",
			Version: "2.1.0",
			Purl:    "pkg:pypi/absl-py@2.1.0",
			BomRef:  "pkg:pypi/absl-py@2.1.0",
			FakeCpe: fmt.Sprintf("cpe:%s:a:abseil:abseil-py:2.1.0:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library"},
		sbomDep{Key: "pypi:attrs@25.1.0",
			Name:    "attrs",
			Version: "25.1.0",
			Purl:    "pkg:pypi/attrs@25.1.0",
			BomRef:  "pkg:pypi/attrs@25.1.0",
			Cpe:     fmt.Sprintf("cpe:%s:a:attrs_project:attrs:25.1.0:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library"},
		sbomDep{Key: "pypi:automat@24.8.1",
			Name:    "automat",
			Version: "24.8.1",
			Purl:    "pkg:pypi/automat@24.8.1",
			BomRef:  "pkg:pypi/automat@24.8.1",
			FakeCpe: fmt.Sprintf("cpe:%s:a:glyph:automat:24.8.1:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library"},
		sbomDep{Key: "pypi:certifi@2025.1.31",
			Name:    "certifi",
			Version: "2025.1.31",
			Purl:    "pkg:pypi/certifi@2025.1.31",
			BomRef:  "pkg:pypi/certifi@2025.1.31",
			Cpe:     fmt.Sprintf("cpe:%s:a:certifi:certifi:2025.1.31:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library"},
		sbomDep{Key: "pypi:twisted@24.11.0",
			Name:    "twisted",
			Version: "24.11.0",
			Purl:    "pkg:pypi/twisted@24.11.0",
			BomRef:  "pkg:pypi/twisted@24.11.0",
			Cpe:     fmt.Sprintf("cpe:%s:a:twisted:twisted:24.11.0:*:*:*:*:*:*:*", cpeVersion),
			Type:    "library"},
	}
)
