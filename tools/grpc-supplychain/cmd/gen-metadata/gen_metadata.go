package main

// This binary is meant to take bazel outputs from grpc and write the necessary
// SBOM files from that. Given this, it's fairly tailored to the kind of
// dependencies we actually find in the grpc C++ repo. In particular,
// it prioritizes github URLs for constructing PURLs, often behind
// grpc-bazel-mirror, and has fallbacks for sourceware.org, ftp.gnu.org, and
// SourceForge mirrors.
//
// Another decision here has been to include dev dependencies, but this could
// be changed by modifying the `includeDevDependencies` constant

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"net/url"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strings"

	"github.com/package-url/packageurl-go"
)

const includeDevDependencies bool = true

var ghPatterns = []*regexp.Regexp{
	// order matters: refs/tags must come before the generic archive form
	regexp.MustCompile(`^/([^/]+)/([^/]+)/releases/download/([^/]+)/`),
	regexp.MustCompile(`^/([^/]+)/([^/]+)/archive/refs/tags/(.+?)\.(?:tar\.gz|tar\.xz|zip)$`),
	regexp.MustCompile(`^/([^/]+)/([^/]+)/archive/(.+?)\.(?:tar\.gz|tar\.xz|zip)$`),
}

var (
	archiveExt  = regexp.MustCompile(`\.(?:tar\.gz|tar\.xz|tar\.bz2|tgz|zip)$`)
	nameVersion = regexp.MustCompile(`^(.+)-(\d[^-]*)$`)
)

const mirrorPrefix = "/grpc-bazel-mirror/"

type commandRunner func(dir, name string, args ...string) (stdout, stderr []byte, err error)

var runCommand commandRunner = func(dir, name string, args ...string) ([]byte, []byte, error) {
	cmd := exec.Command(name, args...)
	cmd.Dir = dir
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	stdoutBytes, stderrBytes := stdout.Bytes(), stderr.Bytes()
	return stdoutBytes, stderrBytes, err
}

func main() {
	genSupplyChain()
}

// Unexpanded means that bazel didn't bother exploring the package's
// dependencies, since it's already done so
// IndirectDependencies is for times when the graph gets pruned and some lower
// down dependencies are therefore not reachable by walking Dependencies,
// so isn't really relevant here (since there are no such restrictions when
// building the graph)
type bazelDep struct {
	Key                  string     `json:"key"`
	Name                 string     `json:"name"`
	Version              string     `json:"version"`
	ApparentName         string     `json:"apparentName"`
	Root                 bool       `json:"root,omitempty"`
	Unexpanded           bool       `json:"unexpanded,omitempty"`
	Dependencies         []bazelDep `json:"dependencies,omitempty"`
	IndirectDependencies []bazelDep `json:"indirectDependencies,omitempty"`
	Cycles               []bazelDep `json:"cycles,omitempty"`
}

// this later needs to get restructured into the requested SBOM format, e.g. CycloneDX
// we use the github.com/google/licensecheck library to fill in license data
type sbomDep struct {
	Key          string
	Name         string
	Version      string // version from the bazel graph
	ApparentName string
	BomRef       string
	Cpe          string
	Licenses     []string
	Purl         string
	Type         string
}

type repoRule struct {
	CanonicalName    string      `json:"canonicalName"`
	RepoRuleName     string      `json:"repoRuleName"`
	RepoRuleBzlLabel string      `json:"repoRuleBzlLabel"`
	ModuleKey        string      `json:"moduleKey"`
	Attribute        []attribute `json:"attribute"`
}

type attribute struct {
	Name                string     `json:"name"`
	Type                string     `json:"type"`
	ExplicitlySpecified bool       `json:"explicitlySpecified"`
	StringValue         string     `json:"StringValue"`
	StringListValue     []string   `json:"stringListValue"`
	StringDictValue     []dictItem `json:"stringDictValue"`
	IntValue            int        `json:"intValue"`
}

type dictItem struct {
	Key   string `json:"key"`
	Value string `json:"value"`
}

func getRootPath() string {
	_, filename, _, ok := runtime.Caller(0)
	if !ok {
		panic("not able to determine source file location")
	}
	return filepath.Clean(filepath.Join(filepath.Dir(filename), "../../../.."))
}

func genSupplyChain() {
	rootPath := getRootPath()
	if err := os.MkdirAll(filepath.Join(rootPath, "BUILD"), 0644); err != nil {
		panic(err)
	}

	depMap := map[string]sbomDep{}
	// TODO: confirm that current sbomDep struct actually includes the
	// information that an sbom.json needs (does it need dependencies?)
	addBazelGraph(depMap, runCommand)
	// TODO: implement addExtensionDeps
	// TODO: figure out how to handle version conflicts
	addExtensionDeps(depMap)
	// TODO: figure out what other sources of dependencies might exist
	// Given that we want to err on the side of overincluding, perhaps
	// include both versions, which would mean including the version as
	// part of the key
	// TODO: perhaps make this a natural sort
	depKeys := slices.Sorted(maps.Keys(depMap))
	for _, k := range depKeys {
		dep := depMap[k]
		completeDepMetadata(&dep, runCommand)
		depMap[k] = dep
	}
	// TODO: format dependencies for SBOM
}

func errorLines(stderr []byte) [][]byte {
	var errs [][]byte
	sc := bufio.NewScanner(bytes.NewReader(stderr))
	for sc.Scan() {
		if line := sc.Bytes(); bytes.HasPrefix(line, []byte("ERROR:")) {
			errs = append(errs, line)
		}
	}
	return errs
}

func validateBazelErrors(errs []byte) (string, bool) {
	pattern := regexp.MustCompile(
		`^ERROR: module extension.+does not generate repository.*$|^ERROR: Results may be incomplete as \d extension failed.$`,
	)
	for _, errBytes := range errorLines(errs) {
		if match := pattern.Match(errBytes); !match {
			return string(errBytes), false
		}
	}
	return "", true
}

func dfsBazelGraph(root bazelDep, depMap map[string]sbomDep) {
	if _, exists := depMap[root.Key]; !exists && root.Key != "<root>" {
		curSbomDep := sbomDep{
			Key:          root.Key,
			Name:         root.Name,
			Version:      root.Version,
			ApparentName: root.ApparentName,
		}
		depMap[root.Key] = curSbomDep
	}
	for _, dep := range root.Dependencies {
		dfsBazelGraph(dep, depMap)
	}
	// This should be a no-op, but I'm including it in case I've misunderstood how
	// indirectDependencies work and am missing some edge case
	for _, dep := range root.IndirectDependencies {
		dfsBazelGraph(dep, depMap)
	}
}

func addBazelGraph(depMap map[string]sbomDep, command commandRunner) {
	rootPath := getRootPath()

	args := []string{"mod", "graph", "--output", "json"}
	if !includeDevDependencies {
		args = append(args, "--ignore_dev_dependency")
	}
	stdoutBytes, stderrBytes, err := command(rootPath, "bazel", args...)

	if err != nil {
		panic(err)
	}
	if errMsg, ok := validateBazelErrors(stderrBytes); !ok {
		panic("Encountered fatal error running `bazel mod graph --output json`:\n" + errMsg)
	}

	depGraph := bazelDep{}
	json.Unmarshal(stdoutBytes, &depGraph)
	// It's assumed that no dependency will be listed multiple times
	// with different versions in the `bazel mod graph` output
	dfsBazelGraph(depGraph, depMap)
}

// Extension-generated packages aren't in bazel mod graph
func addExtensionDeps(depMap map[string]sbomDep) {
}

func getNamePlusVersion(link string) (name, version string, err error) {
	parse, err := url.Parse(link)
	if err != nil {
		return "", "", fmt.Errorf("unable to extract nam,e and version from URL")
	}
	base := path.Base(parse.Path)
	if base == "download" { // SourceForge: .../libpfm-4.11.0.tar.gz/download
		base = path.Base(path.Dir(parse.Path))
	}
	match := nameVersion.FindStringSubmatch(archiveExt.ReplaceAllString(base, ""))
	if match == nil {
		return "", "", fmt.Errorf("unable to extract nam,e and version from URL")
	}
	return match[1], match[2], nil
}

func processGithubUrl(parse *url.URL) (purl string, err error) {
	for _, re := range ghPatterns {
		if m := re.FindStringSubmatch(parse.Path); m != nil {
			p := packageurl.NewPackageURL(packageurl.TypeGithub, m[1], m[2], m[3], nil, "")
			if err := p.Normalize(); err != nil {
				return "", err
			}
			return p.String(), nil
		}
	}
	return "", errors.New("unable to process Githun URL")
}

// PURL format: scheme:type/namespace/name@version?qualifiers#subpath
// return array contains a stripped down url as the first element
// and second element is the version
func processUrls(urls []string) (string, error) {
	for _, link := range urls {
		parse, err := url.Parse(link)
		if err != nil {
			continue
		}
		if parse.Host == "storage.googleapis.com" && strings.HasPrefix(parse.Path, mirrorPrefix) {
			if parse, err = url.Parse("https://" + strings.TrimPrefix(parse.Path, mirrorPrefix)); err != nil {
				continue
			}
		}
		if parse.Host != "github.com" {
			continue
		}
		if purl, err := processGithubUrl(parse); err == nil {
			return purl, nil
		}
	}

	// fall back if there's no github url
	for _, link := range urls {
		if name, version, err := getNamePlusVersion(link); err == nil {
			qualifiers := packageurl.Qualifiers{{Key: "download_url", Value: link}}
			return packageurl.NewPackageURL(packageurl.TypeGeneric, "", name, version, qualifiers, "").String(), nil
		}
	}

	return "", fmt.Errorf("unable to resolve PURL from %v", urls)
}

func getPurl(rule repoRule) string {
	if rule.RepoRuleName == "local_repository" {
		panic(fmt.Sprintf("module %s is a local repository, and may not have an upstream URL", rule.ModuleKey))
	}
	var urls []string
	for _, attrib := range rule.Attribute {
		if attrib.Name == "urls" {
			urls = attrib.StringListValue
			if len(urls) == 0 {
				panic(fmt.Sprintf("No urls found in attributes for module %s", rule.ModuleKey))
			}
			break
		}
	}
	if urls == nil {
		panic(fmt.Sprintf("No urls found in attributes for module %s", rule.ModuleKey))
	}
	purl, err := processUrls(urls)
	// This should never trigger but is included in case I've misunderstood things
	if err != nil {
		panic("Not able to construct PURL for module:\n" + rule.ModuleKey)
	}
	return purl
}

func completeDepMetadata(dep *sbomDep, command commandRunner) {
	// The following fields need to be added to the sbomDep struct:
	// BomRef       string
	// Cpe          string
	// Licenses     []string
	// Purl         string
	// Type         string
	rootPath := getRootPath()
	args := []string{"mod", "show_repo", "--output=streamed_jsonproto"}
	if !includeDevDependencies {
		args = append(args, "--ignore_dev_dependency")
	}
	args = append(args, dep.Key)

	stdoutBytes, stderrBytes, err := command(rootPath, "bazel", args...)
	if err != nil {
		panic(err)
	}
	if errMsg, ok := validateBazelErrors(stderrBytes); !ok {
		panic(fmt.Sprintf("Encountered fatal error running `bazel mod show_repo %s:\n%s`", dep.Key, errMsg))
	}

	rule := repoRule{}
	json.Unmarshal(stdoutBytes, &rule)
	dep.Purl = getPurl(rule)
}
