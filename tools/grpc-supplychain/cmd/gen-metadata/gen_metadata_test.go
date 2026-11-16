package main

import (
	"encoding/json"
	"fmt"
	"maps"
	"os"
	"path/filepath"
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

func getJsonFilePath() string {
	rootPath := getRootPath()
	return filepath.Join(
		rootPath, "tools", "grpc-supplychain", "cmd", "gen-metadata", "testdata", "bazel_mod_graph.json",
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
