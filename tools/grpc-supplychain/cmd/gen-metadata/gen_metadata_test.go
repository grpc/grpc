package main

import (
	"encoding/json"
	"fmt"
	"io"
	"maps"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"testing"
)

var expectedGraphDeps = []sbomDep{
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

var expectedPurls = []string{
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

func sbomDepEqual(a, b sbomDep) bool {
	return a.Key == b.Key &&
		a.Name == b.Name &&
		a.Version == b.Version &&
		a.ApparentName == b.ApparentName &&
		a.BomRef == b.BomRef &&
		a.Cpe == b.Cpe &&
		a.Purl == b.Purl &&
		a.Type == b.Type &&
		slices.Equal(a.Licenses, b.Licenses)
}

func getSortedDepSlice(depMap map[string]sbomDep) []sbomDep {
	depKeys := slices.Sorted(maps.Keys(depMap))
	var graphDeps []sbomDep
	for _, dep := range depKeys {
		graphDeps = append(graphDeps, depMap[dep])
	}
	return graphDeps

}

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

var getDynamicKey func() string

// This is just does a linear scan of the jsonl file for the rule with the matching key
// We use a dynamic binding with getDynamicKey to fetch the right ModuleKey for the dependency
var fakeShowRepoRunner commandRunner = func(_, _ string, _ ...string) (stdout, stderr []byte, err error) {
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
