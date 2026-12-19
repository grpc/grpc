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
	"context"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"maps"
	"net/url"
	"os"
	"os/exec"
	"os/signal"
	"path"
	"path/filepath"
	"regexp"
	"runtime/debug"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unicode"
	"unicode/utf8"

	"github.com/package-url/packageurl-go"

	"grpc-supplychain/internal/sbomgen"
)

const cpeVersion string = "2.3"

// Controls whether CPEs only present in a CVE record is treated the same as a CPE
// in the NVD dictionary (https://nvd.nist.gov/products/cpe)
const acceptCveCpes bool = true

var includeDevDependencies bool = true

var workingDir string
var workingDirArg = flag.String("workspace", ".", "Working directory for bazel workspace to run bazel commands")
var verifyCpes = flag.Bool("verify_cpes", false, "Check every CPE entry against the NVD CPE dictionary and CVEs in the NVD")
var ignoreDevDependency = flag.Bool("ignore_dev_dependency", !includeDevDependencies, "Ignore dev dependencies for SBOM generation")
var outputPath string
var format string

var runCtx = context.Background()

func main() {
	flag.StringVar(&outputPath, "output", "", "Path for output file, pass - to write to STDOUT")
	flag.StringVar(&outputPath, "o", "", "Path for output file, pass - to write to STDOUT")
	flag.StringVar(&format, "format", "cyclonedx", "Format for writing SBOM json file, e.g. cyclonedx")
	flag.StringVar(&format, "f", "cyclonedx", "Format for writing SBOM json file, e.g. cyclonedx")
	flag.Parse()
	if *verifyCpes {
		os.Exit(runVerifyCpes())
	}
	if !slices.Contains(sbomFormats, format) {
		panic(fmt.Sprintf("ERROR: invalid format passed with --format/-f: %s", format))
	}

	// so that cleanup happens even when process killed by SIGTERM or SIGINT
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	runCtx = ctx

	var err error
	workingDir, err = filepath.Abs(filepath.Clean(*workingDirArg))
	if err != nil {
		panic(fmt.Errorf("ERROR: unable to set workingDir from optional CLI argument %s with error %w", *workingDirArg, err))
	}
	workingDirInfo, err := os.Stat(workingDir)
	if err != nil {
		panic(err)
	}
	if !workingDirInfo.IsDir() {
		panic("ERROR: workspace is not a directory")
	}
	if *ignoreDevDependency {
		includeDevDependencies = false
	}

	if outputPath == "" {
		outputPath = workingDir
	}

	genSupplyChain(outputPath, sbomFormat(format))
}

// constants, module level variables, and types

var ghPatterns = []*regexp.Regexp{
	// order matters: refs/tags must come before the generic archive form
	regexp.MustCompile(`^/([^/]+)/([^/]+)/releases/download/([^/]+)/`),
	regexp.MustCompile(`^/([^/]+)/([^/]+)/archive/refs/tags/(.+?)\.(?:tar\.gz|tar\.xz|zip)$`),
	regexp.MustCompile(`^/([^/]+)/([^/]+)/archive/(.+?)\.(?:tar\.gz|tar\.xz|zip)$`),
}

var (
	archiveExt      = regexp.MustCompile(`\.(?:tar\.gz|tar\.xz|tar\.bz2|tgz|zip)$`)
	nameVersion     = regexp.MustCompile(`^(.+)-(\d[^-]*)$`)
	cpeSpecialChars = regexp.MustCompile(`[^a-z0-9._-]`)
	versionPrefix   = regexp.MustCompile(`^v(\d)`)
	hashPattern     = regexp.MustCompile(`^[0-9a-f]{40}$`)
	// The pattern here could also be
	// `^v?\d+(?:\.\d+)*(?:[-.]?(rc|alpha|beta)(?:\.?\d+)?)?$|^\d{4}-\d{2}-\d{2}$`
	// which would allow something like beta2.2.3, but it is rather unlikely
	// that a form like this would be in the NVD.
	// NOTE: right now, we completely reject bcr versions from the bazel
	// central registry. This is safe, but rejects some perfectly valid
	// cases where the BCR version matches the upstream version. Ideally,
	// we would accept bcr versions initially, and then validate that the
	// bcr release tag specifies a specific version.
	cpeVersionPattern = regexp.MustCompile(`^v?\d+(?:\.\d+)*(?:[-.]?(rc|alpha|beta)(?:\.?\d+)?)?$|^\d{4}-\d{2}-\d{2}$`)
)

const httpArchiveUsageSuffix = "%@bazel_tools//tools/build_defs/repo:http.bzl http_archive"

const mirrorPrefix = "/grpc-bazel-mirror/"

const pipLockfileName = "requirements.bazel.txt"

type commandRunner func(dir, name string, args ...string) (stdout, stderr []byte, err error)

// This is always used as the commandRunner for the application proper,
// alternative commandRunner functions are used in unit tests.
var runCommand commandRunner = func(dir, name string, args ...string) ([]byte, []byte, error) {
	cmd := exec.CommandContext(runCtx, name, args...)
	cmd.Env = append(os.Environ(),
		"GIT_TERMINAL_PROMPT=0",
		"GIT_NO_LAZY_FETCH=1")
	cmd.Dir = dir
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	if runCtx.Err() != nil {
		panic(fmt.Sprintf("interrupted while running %s %v", name, args))
	}
	stdoutBytes, stderrBytes := stdout.Bytes(), stderr.Bytes()
	return stdoutBytes, stderrBytes, err
}

type extensionUsage struct {
	Key       string   `json:"key"`
	UsedRepos []string `json:"used_repos"`
}

// Unexpanded means that bazel didn't bother exploring the package's
// dependencies, since it's already done so.
// IndirectDependencies is for times when the graph gets pruned and some lower
// down dependencies are therefore not reachable by walking Dependencies,
// so isn't really relevant here (since there are no such restrictions when
// building the graph).
type bazelDep struct {
	Key                  string           `json:"key"`
	Name                 string           `json:"name"`
	Version              string           `json:"version"`
	ApparentName         string           `json:"apparentName"`
	Root                 bool             `json:"root,omitempty"`
	Unexpanded           bool             `json:"unexpanded,omitempty"`
	Dependencies         []bazelDep       `json:"dependencies,omitempty"`
	IndirectDependencies []bazelDep       `json:"indirectDependencies,omitempty"`
	Cycles               []bazelDep       `json:"cycles,omitempty"`
	ExtensionUsages      []extensionUsage `json:"extensionUsages"`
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

// The setup here is meant to make it easier to add handling for further kinds
// of extensions.
var extensionPrefixes = map[string]string{
	"pip": "pypi",
}

type extensionHandlerFunction = func(dep *sbomgen.SbomDep) error

var extensionHandlers = map[string]extensionHandlerFunction{
	"pypi": handlePypiDep,
}

// orchestrator for application logic

type sbomFormat string

const cyclonedx sbomFormat = "cyclonedx"

var sbomFormats = []string{string(cyclonedx)}

func genSupplyChain(outputPath string, format sbomFormat) {
	depMap := map[string]sbomgen.SbomDep{}
	root := addBazelGraph(depMap, runCommand)
	if pyReqFile, err := findPyReqFile(workingDir); err == nil {
		addPipDeps(depMap, pyReqFile, &root)
	}
	depKeys := slices.Sorted(maps.Keys(depMap))
	for _, k := range depKeys {
		dep := depMap[k]
		completeDepMetadata(&dep, runCommand)
		depMap[k] = dep
	}

	metadata := sbomgen.BomMetadata{Timestamp: time.Now().UTC(), ToolName: "grpc-supplychain", ToolVersion: toolVersion()}
	// Not sure how relevant it is, but might as well respect SOURCE_DATE_EPOCH
	if epochTime := os.Getenv("SOURCE_DATE_EPOCH"); epochTime != "" {
		secs, err := strconv.ParseInt(epochTime, 10, 64)
		if err == nil { // if no error
			metadata.Timestamp = time.Unix(secs, 0).UTC()
		} else {
			fmt.Fprintf(os.Stderr, "WARNING: unable to parse SOURCE_DATE_EPOCH env variable which has %s, defaulting to current time\n", epochTime)
		}
	}
	switch format {
	case cyclonedx:
		// main ensures that outputPath isn't empty
		if outputPath == "-" {
			outputPath = ""
		} else {
			info, err := os.Stat(outputPath)
			if err == nil && info.IsDir() {
				outputPath = filepath.Join(outputPath, "sbom.cdx.json")
			} else if err != nil && !errors.Is(err, fs.ErrNotExist) {
				panic(err)
			}
		}
		if err := sbomgen.WriteCdxBom(root, depMap, metadata, outputPath); err != nil {
			panic(err)
		}
	default:
		panic(fmt.Sprintf("ERROR: unexpected SBOM format: %s", format))
	}
}

// utils

// Walk up from workingDir looking for the Bazel project root (workspace)
func findWorkspace(dir string) string {
	if workspaceDir, err := findWorkspaceWalkUp(dir); err != nil {
		panic(err)
	} else {
		return workspaceDir
	}
}

func findWorkspaceWalkUp(dir string) (string, error) {
	files, err := os.ReadDir(dir)
	if err != nil {
		panic(err)
	}

	for _, file := range files {
		if !file.IsDir() && file.Name() == "MODULE.bazel" {
			return dir, nil
		}
	}
	if filepath.Dir(dir) == dir {
		return "", errors.New("bazel workspace not found")
	}
	return findWorkspaceWalkUp(filepath.Dir(dir))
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

func toolVersion() string {
	info, ok := debug.ReadBuildInfo()
	if !ok {
		return "unknown"
	}
	var rev string
	var dirty bool
	for _, s := range info.Settings {
		switch s.Key {
		case "vcs.revision":
			rev = s.Value
		case "vcs.modified":
			dirty = s.Value == "true"
		}
	}
	if rev == "" {
		return "unknown"
	}
	if dirty {
		rev += "-dirty"
	}
	return rev
}

// bazel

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

// If dev dependencies are included, we get some harmless errors that
// nevertheless give an exit code of 2. This function only returns an error if
// it's something we haven't ruled in as acceptable.
func validateExitError(commandErr error, stdoutBytes []byte, stderrBytes []byte, commandString string) error {
	if commandErr == nil {
		return nil
	}
	var exitErr *exec.ExitError
	if !errors.As(commandErr, &exitErr) || exitErr.ExitCode() != 2 {
		return fmt.Errorf("ERROR: %s failed\n%w\n%s", commandString, commandErr, string(stderrBytes))
	}
	return nil
}

// This works with the Unmarshalled output from `bazel mod graph --output=json`.
func dfsBazelGraph(root bazelDep, depMap map[string]sbomgen.SbomDep) {
	// Note that dependencies will only be listed for one node for a given dependency.
	var dependsOn []string
	for _, dep := range root.Dependencies {
		dependsOn = append(dependsOn, dep.Key)
	}
	// Probably better to check if root == true
	if _, exists := depMap[root.Key]; !exists && root.Key != "<root>" {
		// Not the optimal solution, but fine for intended scale
		curSbomDep := sbomgen.SbomDep{
			Key:          root.Key,
			Name:         root.Name,
			Version:      root.Version,
			ApparentName: root.ApparentName,
			DependsOn:    dependsOn,
		}
		depMap[root.Key] = curSbomDep
	} else if len(dependsOn) > 0 && root.Key != "<root>" {
		sbomDepWithDependsOn := depMap[root.Key]
		sbomDepWithDependsOn.DependsOn = dependsOn
		depMap[root.Key] = sbomDepWithDependsOn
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

type repoType string

const (
	githubRepo    repoType = "github"
	gitlabRepo    repoType = "gitlab"
	bitbucketRepo repoType = "bitbucket"
	codebergRepo  repoType = "codeberg"
	localRepo     repoType = "local"
)

func getRepoType(command commandRunner) (repoT repoType, err error) {
	args := []string{"remote"}
	stdoutBytes, _, err := command(workingDir, "git", args...)
	if err != nil {
		// "local" also serves as first value for error returns
		return "local", err
	}

	remotes := strings.Split(string(stdoutBytes), "\n")
	remotes = slices.DeleteFunc(remotes, func(s string) bool { return len(s) == 0 })

	if len(remotes) == 0 {
		return "local", nil
	}

	// prioritize "origin" remote, then "upstream"
	if len(remotes) > 1 {
		for i, remote := range remotes {
			if remote == "origin" {
				copy(remotes[1:i+1], remotes[0:i])
				remotes[0] = "origin"
			} else if remote == "upstream" {
				if remotes[0] == "origin" {
					if i == 1 {
						continue
					}
					copy(remotes[2:i+1], remotes[1:i])
					remotes[1] = "upstream"
				} else {
					copy(remotes[1:i+1], remotes[0:i])
					remotes[0] = "upstream"
				}
			}
		}
	}

	var errMsgs []string

	var isExpectedRepoType = func(typeString string) bool {
		switch repoType(typeString) {
		case githubRepo, gitlabRepo, bitbucketRepo, codebergRepo:
			return true
		default:
			errMsgs = append(errMsgs, fmt.Sprintf("encountered unexpected repo type: %s", typeString))
			return false
		}
	}

	var getRemoteUrl = func(remote string) (string, error) {
		args := []string{"remote", "get-url", remote}
		stdoutBytes, stderrBytes, err := command(workingDir, "git", args...)
		if err != nil {
			return "", fmt.Errorf("ERROR: while trying to access remote URL with git for remote %s, encountered stderr %s and error %w", remote, string(stderrBytes), err)
		}
		return strings.TrimSpace(string(stdoutBytes)), nil
	}

	for _, remote := range strings.Split(string(stdoutBytes), "\n") {
		remoteUrl, err := getRemoteUrl(remote)
		if err != nil {
			errMsgs = append(errMsgs, err.Error())
			continue
		}
		urlScheme, urlRem, found := strings.Cut(remoteUrl, "://")
		if !found {
			if strings.HasPrefix(remoteUrl, "git@") {
				// to force SCP-like syntax into SSH URL format
				urlScheme = "ssh"
				urlRem = remoteUrl
			} else {
				errMsgs = append(errMsgs, fmt.Sprintf("encountered invalid git remote %s and remote URL: %s", remote, remoteUrl))
				continue
			}
		}
		if urlScheme == "https" {
			typeString, _, _ := strings.Cut(urlRem, ".")
			if isExpectedRepoType(typeString) {
				return repoType(typeString), nil
			}
		} else if urlScheme == "ssh" {
			if !strings.HasPrefix(urlRem, "git@") {
				errMsgs = append(errMsgs, fmt.Sprintf("for remote repo %s, git remote URL not recognizable as git URL: %s", remote, remoteUrl))
				continue
			}
			typeString, _, _ := strings.Cut(strings.TrimPrefix(urlRem, "git@"), ".")
			if isExpectedRepoType(typeString) {
				return repoType(typeString), nil
			}

		} else {
			errMsgs = append(errMsgs, fmt.Sprintf("encountered invalid git remote %s with URL: %s", remote, remoteUrl))
		}

	}

	// "local" is just to satisfy return type here
	return "local", fmt.Errorf("ERROR: unable to get remote repo type.\n%s", strings.Join(errMsgs, "\n"))
}

// This is a bit of placeholder for actually using git to get all the data.
func getRootPurl(root bazelDep, command commandRunner) (purl string, err error) {
	// figure out git repository type
	repoType, err := getRepoType(command)
	if err != nil {
		return "", err
	}
	args := []string{"rev-parse", "HEAD"}
	stdoutBytes, stderrBytes, err := command(workingDir, "git", args...)
	commitHash := strings.TrimSpace(string(stdoutBytes))
	if err != nil {
		return "", fmt.Errorf("ERROR: encountered %w with STDERR \n%s", err, string(stderrBytes))
	}
	return "pkg:" + string(repoType) + "/" + root.Name + "/" + root.Name + "@" + commitHash, nil
}

func getRoot(root bazelDep, command commandRunner) (rootDep sbomgen.SbomDep, err error) {
	var dependsOn []string
	for _, dep := range root.Dependencies {
		dependsOn = append(dependsOn, dep.Key)
	}

	rootKey := root.Name + "@" + root.Version
	rootPurl, err := getRootPurl(root, command)
	if err != nil {
		return sbomgen.SbomDep{}, err
	}

	// note that the root lacks a CPE
	return sbomgen.SbomDep{
		Key:          rootKey,
		Name:         root.Name,
		ApparentName: root.ApparentName,
		Version:      root.Version,
		DependsOn:    dependsOn,
		BomRef:       rootKey,
		Purl:         rootPurl,
		Type:         "library",
	}, nil
}

// Return value gives hub repo names from the root module imports so that
// handling dependencies from hubs downstream has necessary metadata.
// Right now, this is a little crude, in that it works partly by mutating
// depMap and partly be returning the root as an sbomDep struct.
func addBazelGraph(depMap map[string]sbomgen.SbomDep, command commandRunner) sbomgen.SbomDep {
	// including extension_info=repos let's us include any repos imported with
	// use_repo under extensionUsages on nodes.
	args := []string{"mod", "graph", "--output", "json", "--extension_info=repos"}
	if !includeDevDependencies {
		args = append(args, "--ignore_dev_dependency")
	}
	stdoutBytes, stderrBytes, err := command(workingDir, "bazel", args...)
	commandString := "bazel " + strings.Join(args, " ")
	if errMsg, ok := validateBazelErrors(stderrBytes); !ok {
		panic(fmt.Errorf("ERROR: encountered fatal error running `%s`:\n%s", commandString, errMsg))
	}
	if err := validateExitError(err, stdoutBytes, stderrBytes, commandString); err != nil {
		panic(err)
	}

	depGraph := bazelDep{}
	json.Unmarshal(stdoutBytes, &depGraph)
	// It's assumed that no dependency will be listed multiple times
	// with different versions in the `bazel mod graph` output.
	dfsBazelGraph(depGraph, depMap)
	var httpArchives []string
	addRootHttpArchive(depGraph, depMap, &httpArchives)

	root, err := getRoot(depGraph, command)
	if err != nil {
		panic(err)
	}
	root.DependsOn = append(root.DependsOn, httpArchives...)
	return root
}

func addRootHttpArchive(root bazelDep, depMap map[string]sbomgen.SbomDep, httpArchives *[]string) {
	for _, usage := range root.ExtensionUsages {
		if !strings.HasSuffix(usage.Key, httpArchiveUsageSuffix) {
			continue
		}
		for _, name := range usage.UsedRepos {
			key := "@" + name
			if _, exists := depMap[key]; !exists {
				depMap[key] = sbomgen.SbomDep{Key: key, Name: name, ApparentName: name}
			}
			*httpArchives = append(*httpArchives, key)
		}
	}
}

func getNamePlusVersion(link string) (name, version string, err error) {
	parse, err := url.Parse(link)
	if err != nil {
		return "", "", fmt.Errorf("ERROR: unable to extract name and version from URL")
	}
	base := path.Base(parse.Path)
	if base == "download" { // SourceForge: .../libpfm-4.11.0.tar.gz/download
		base = path.Base(path.Dir(parse.Path))
	}
	match := nameVersion.FindStringSubmatch(archiveExt.ReplaceAllString(base, ""))
	if match == nil {
		return "", "", fmt.Errorf("ERROR: unable to extract name and version from URL")
	}
	return match[1], match[2], nil
}

// The version from dep.Purl is assumed to be hash whenever this function is
// called right now, this finds the first version that matches the glob pattern
// passed to `git describe` so if the first pattern that matches isn't a valid
// version(e.g. ends in `-rc1`), we fall back to * even if a valid version
// exists at an earlier point for now this is acceptable, since we're only
// really promising to try to find the version from a commit hash, and prefer to
// err on the side of failing to find a version (-> false positives for CVEs).
// This should however be modified to fetch all tags, and then find the most
// tag that's in a suitable version format.
func hashToVersion(sha string, repoUrl string, command commandRunner, modKey string) (inferredVersion string, err error) {
	tmpDirPath, err := os.MkdirTemp("", "grpc-supplychain-")
	// panic because this not working suggests a deeper issue with the setup
	if err != nil {
		panic(fmt.Errorf("ERROR: fatal error calling `os.MkdirTemp`: %w", err))
	}
	defer os.RemoveAll(tmpDirPath)
	args := []string{"clone", "--filter=tree:0", "--no-checkout", "--quiet", repoUrl, tmpDirPath}
	_, stderrBytes, err := command(workingDir, "git", args...)
	if err != nil {
		fmt.Fprintf(os.Stderr, "WARNING: unable to clone git repo for %s with error: %s\n", modKey, string(stderrBytes))
		return "", fmt.Errorf("ERROR: unable to clone repo at %s for dep %s with error: %s", repoUrl, modKey, string(stderrBytes))
	}
	// check that the commit hash can actually be found
	args = []string{"cat-file", "-e", sha + "^{commit}"}
	_, stderrBytes, err = command(tmpDirPath, "git", args...)
	if err != nil {
		fmt.Fprintf(os.Stderr, "WARNING: unable to find commit from hash for %s with error: %s\n", modKey, string(stderrBytes))
		return "", fmt.Errorf("ERROR: unable to find commit for hash %s for dep %s at url %s with error: %s", sha, modKey, repoUrl, string(stderrBytes))
	}

	args = []string{"describe", "--tags", "--abbrev=0", "--match", "v[0-9]*", "--match", "[0-9]*", sha}
	stdoutBytes, stderrBytes, err := command(tmpDirPath, "git", args...)
	if err != nil {
		fmt.Fprintf(os.Stderr, "WARNING: unable to find version from commit hash for %s with error: %s\n", modKey, string(stderrBytes))
		err = fmt.Errorf("ERROR: unable to run git describe for hash %s for dep %s at url %s with error: %s", sha, modKey, repoUrl, string(stderrBytes))
		return "", err
	}
	inferredVersion = strings.TrimSpace(string(stdoutBytes))
	if !cpeVersionPattern.MatchString(inferredVersion) {
		fmt.Fprintf(os.Stderr, "WARNING: output tag %s doesn't seem to be a version for dep %s\n", inferredVersion, modKey)
		err = fmt.Errorf("ERROR: output tag %s doesn't seem to be a version for dep %s", inferredVersion, modKey)
		return "", err
	}

	return inferredVersion, nil
}

// extension repos managed by extension hub

// pip / pypi

// this needs to be passed the wheel data as well
func handlePypiDep(dep *sbomgen.SbomDep) error {
	name, version, found := strings.Cut(strings.TrimPrefix(dep.Key, "pypi:"), "@")
	if !found {
		return errors.New("ERROR: invalid string passed to handlePypiDep")
	}
	urlObject := packageurl.NewPackageURL(packageurl.TypePyPi, "", name, version, nil, "")
	dep.Purl = urlObject.ToString()

	dep.ExternalReferences = []sbomgen.SbomExternalRef{{
		Url: fmt.Sprintf("https://pypi.org/project/%s/%s/", name, version),
		// "distribution" rather than "source-distribution" for pip
		Type:    "distribution",
		Comment: "hashes are the pinned hashes from pip-compile",
		Hashes:  dep.Hash,
	}}

	return nil
}

func findPyReqFile(dir string) (string, error) {
	workspace := findWorkspace(dir)
	lockFileName := "requirements.bazel.lock"
	files, err := os.ReadDir(workspace)
	if err != nil {
		panic(err)
	}
	for _, file := range files {
		if !file.IsDir() && file.Name() == lockFileName {
			return filepath.Join(workspace, lockFileName), nil
		}
	}
	return "", fmt.Errorf("ERROR: %s not found in %s", lockFileName, workspace)
}

func processPipDep(depMap map[string]sbomgen.SbomDep, lineBuffer []string, lockFileName string, root *sbomgen.SbomDep, depEdges map[string][]string, packageNameToKey map[string]string) {
	whiteSpaceIdx := strings.IndexFunc(lineBuffer[0], unicode.IsSpace)
	var packageString string
	var pipMarker string
	if whiteSpaceIdx == -1 {
		packageString = strings.TrimSuffix(lineBuffer[0], " \\")
	} else {
		packageString = string(lineBuffer[0][:whiteSpaceIdx])
		if _, environmentMarkers, found := strings.Cut(lineBuffer[0], ";"); found {
			pipMarker = strings.TrimSpace(strings.TrimSuffix(environmentMarkers, " \\"))
		}
	}
	name, version, found := strings.Cut(packageString, "==")
	if !found {
		panic(fmt.Sprintf("ERROR: fatal error parsing pip package name and version for package data %v", lineBuffer))
	}
	var properties []sbomgen.SbomProperty
	if len(pipMarker) > 0 {
		properties = append(properties, sbomgen.SbomProperty{Name: "grpc:pip:marker", Value: pipMarker})
	}
	moduleKey := fmt.Sprintf("%s:%s@%s", extensionPrefixes["pip"], name, version)
	packageNameToKey[name] = moduleKey

	var hashes []string
	i := 1
	for i < len(lineBuffer) {
		line := lineBuffer[i]
		line = strings.TrimSuffix(strings.TrimSpace(line), " \\")
		if strings.HasPrefix(line, "--hash") {
			_, hashVal, found := strings.Cut(line, "=")
			if !found {
				panic(fmt.Sprintf("ERROR: fatal error parsing pip package hashes for lock data %v", lineBuffer))
			}
			algorithm, hash, found := strings.Cut(hashVal, ":")
			if !found {
				panic(fmt.Sprintf("ERROR: fatal error parsing pip package hashes for lock data %v", lineBuffer))
			}
			hashes = append(hashes, algorithm+"-"+hash)
			i++
		} else if strings.HasPrefix(line, "# via") {
			// Assume that dependency lines will immediately follow `# via` line, and that
			// parent package be listed per line in the via block (the first line can have
			// zero).
			remLine := strings.TrimSpace(strings.TrimPrefix(line, "# via"))
			if remLine == "-r "+lockFileName {
				root.DependsOn = append(root.DependsOn, moduleKey)
			} else if len(remLine) > 0 {
				lineFields := strings.Fields(remLine)
				if len(lineFields) != 1 {
					panic("ERROR: unexpected formatting for dependency edges in pip lock file")
				}
				depEdges[remLine] = append(depEdges[remLine], moduleKey)
			}
			i++
			for i < len(lineBuffer) {
				line = strings.TrimSpace(lineBuffer[i])
				if len(line) <= 2 || line[0] != byte('#') {
					break
				}
				line = strings.TrimSpace(strings.TrimPrefix(line, "#"))
				if line == "-r "+lockFileName {
					root.DependsOn = append(root.DependsOn, moduleKey)
					i++
					continue
				}
				lineFields := strings.Fields(line)
				if len(lineFields) != 1 {
					break
				}
				remLine = lineFields[0]
				depEdges[remLine] = append(depEdges[remLine], moduleKey)
				i++
			}
		} else {
			i++
		}

	}
	depMap[moduleKey] = sbomgen.SbomDep{Key: moduleKey, Name: name, Version: version, Hash: hashes, Properties: properties}
}

// NOTE: we ignore `# via ...` lines for now, but those could be useful for
// determining via graph edges whether a Python dependency is effectively a dev
// dependency (which would add significant complexity)

// Then, do a batched call to
// `bazel mod show_repo --output=streamed_jsonproto [--ignore_dev_dependency] <every module key> @<each http_archive repo> @grpc_python_dependencies`
// this gives @name for pparentName and @@name for canonicalName.
// Then, do one batched
// ` bazel mod show_repo --output=streamed_jsonproto [--ignore_dev_dependency] @@rules_python++pip+grpc_python_dependencies_310_absl_py_py3_none_any_526a04ea …`
// the prefix is the hub's canonicalName with the hub name removed.
//Each whl_library result gives requirement, filename, sha256
//and urls, identified by canonicalName.

// Extension-generated packages aren't in bazel mod graph.
// Expects pointer to root sbomDep to avoid excessive copying for a node with
// a relatively large amount of data.
func addPipDeps(depMap map[string]sbomgen.SbomDep, pyReqPath string, root *sbomgen.SbomDep) {
	// Contents of the requirements.bazel.lock file (pyReqPath) include all
	// pip-managed dependencies needed at build time
	fileBytes, err := os.ReadFile(pyReqPath)
	if err != nil {
		panic(err)
	}

	// There's no guarantee that a package is encountered after the package that depends on it.
	// Additionally, `# via` lines give the plain package name, not a usable key for depMap.
	// So these edges have to be added after we've added all the pip dependencies to depMap.
	depEdges := make(map[string][]string)
	packageNameToKey := make(map[string]string)

	var lineBuffer []string
	lines := strings.Split(string(fileBytes), "\n")
	for _, line := range lines {
		// relevant lines starting with # should have indentation
		if len(line) == 0 {
			continue
		}
		if line[0] == byte('#') {
			if len(lineBuffer) > 0 {
				lineBuffer = append(lineBuffer, line)
			}
			continue
		}
		firstRune, _ := utf8.DecodeRuneInString(line)
		if unicode.IsSpace(firstRune) {
			lineBuffer = append(lineBuffer, line)
			continue
		}
		if len(lineBuffer) > 0 {
			processPipDep(depMap, lineBuffer, pipLockfileName, root, depEdges, packageNameToKey)
		}
		lineBuffer = lineBuffer[:0]
		lineBuffer = append(lineBuffer, line)
	}
	if len(lineBuffer) > 0 {
		processPipDep(depMap, lineBuffer, pipLockfileName, root, depEdges, packageNameToKey)
	}

	for depName, children := range depEdges {
		depKey, ok := packageNameToKey[depName]
		if !ok {
			panic(fmt.Sprintf("ERROR: depName from pip packages %s not recognized", depName))
		}
		updatedSbom, ok := depMap[depKey]
		// this is probably not necessary, but good to ensure the invariant holds
		if !ok {
			panic(fmt.Sprintf("ERROR: module key from pip packages %s not recognized", depKey))
		}
		updatedSbom.DependsOn = append(updatedSbom.DependsOn, children...)
		depMap[depKey] = updatedSbom
	}
}

// git / github and working with remote repositories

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
	return "", errors.New("unable to process Github URL")
}

// PURL format: scheme:type/namespace/name@version?qualifiers#subpath
// Returned string is a PURL from an http_archive's URLs. Github URLs are
// preferred, mirror URLs are resolved to their upstream, and the fallback is to a generic PURl with a download_url qualifier.
func processUrls(urls []string) (string, error) {
	for _, link := range urls {
		if upstream, ok := mirrorOf(link); ok {
			link = upstream
		}
		parse, err := url.Parse(link)
		if err != nil {
			continue
		}
		if parse.Host != "github.com" {
			continue
		}
		if purl, err := processGithubUrl(parse); err == nil {
			return purl, nil
		}
	}

	// fall back if there's no github URL, to a mirror only if no upstream URL can
	// be parsed.
	for _, useMirror := range []bool{false, true} {
		for _, link := range urls {
			if _, isMirror := mirrorOf(link); isMirror != useMirror {
				continue
			}
			if name, version, err := getNamePlusVersion(link); err == nil {
				qualifiers := packageurl.Qualifiers{{Key: "download_url", Value: link}}
				return packageurl.NewPackageURL(packageurl.TypeGeneric, "", name, version, qualifiers, "").String(), nil
			}
		}
	}

	return "", fmt.Errorf("ERROR: unable to resolve PURL from %v", urls)
}

// Helper to figure out if an SbomExternalRef is a mirror and get upstream.
// Currently, this is not exhaustive of the kinds of mirror urls a Bazel project
// could include.
func mirrorOf(refUrl string) (upstream string, isMirror bool) {
	url, err := url.Parse(refUrl)
	if err != nil {
		return "", false
	}
	var path string
	switch {
	case url.Host == "mirror.bazel.build":
		path = strings.Trim(url.Path, "/")
	case url.Host == "storage.googleapis.com" && strings.HasPrefix(url.Path, mirrorPrefix):
		path = strings.TrimPrefix(url.Path, mirrorPrefix)
	default:
		return "", false
	}
	if path == "" {
		return "", false
	}
	return "https://" + path, true
}

// This function is meant for dependencies managed by bazel directly, not by a hub extension.
func getPurl(rule repoRule) (purl string, externalRefs []sbomgen.SbomExternalRef, hash []string, props []sbomgen.SbomProperty) {
	if rule.RepoRuleName == "local_repository" {
		panic(fmt.Sprintf("ERROR: rule with canonicalName %s and ModuleKey %s points to a local repository, and may not have an upstream URL", rule.CanonicalName, rule.ModuleKey))
	}

	var urls []string

	for _, attrib := range rule.Attribute {
		// the integrity attribute is in base64, the sha256 attribute is hex
		if attrib.Name == "integrity" {
			if len(attrib.StringValue) > 0 {
				integrityHashes := strings.Fields(attrib.StringValue)
				for _, integrityHash := range integrityHashes {
					algorithm, hashVal, found := strings.Cut(integrityHash, "-")
					if !found {
						panic(fmt.Sprintf("ERROR: rule with canonicalName %s and ModuleKey %s has no algorithm specification for hash value %s", rule.CanonicalName, rule.ModuleKey, integrityHash))
					}
					byteHash, err := base64.StdEncoding.DecodeString(hashVal)
					if err != nil {
						panic(err)
					}
					hexHash := hex.EncodeToString(byteHash)
					hash = append(hash, algorithm+"-"+hexHash)
				}
			} else if len(attrib.StringListValue) > 0 {
				for _, hashVal := range attrib.StringListValue {
					if len(hashVal) == 0 {
						continue
					}
					algorithm, hashComponent, found := strings.Cut(hashVal, "-")
					if !found {
						panic(fmt.Sprintf("ERROR: rule with canonicalName %s and ModuleKey %s has no algorithm specification for hash value %s", rule.CanonicalName, rule.ModuleKey, hashVal))
					}
					byteHash, err := base64.StdEncoding.DecodeString(hashComponent)
					if err != nil {
						panic(err)
					}
					hexHash := hex.EncodeToString(byteHash)
					hash = append(hash, algorithm+"-"+hexHash)
				}
			}
			continue
		}
		if attrib.Name == "url" {
			if len(attrib.StringValue) > 0 {
				urls = append(urls, attrib.StringValue)
			}
			continue
		}
		if attrib.Name == "urls" {
			for _, url := range attrib.StringListValue {
				if len(url) > 0 {
					urls = append(urls, url)
				}
			}
			continue
		}
		// sha256 always comes after integrity
		if attrib.Name == "sha256" {
			if len(attrib.StringValue) > 0 {
				hash = append(hash, "sha256-"+attrib.StringValue)
			} else if len(attrib.StringListValue) > 0 {
				for _, hashValue := range attrib.StringListValue {
					if len(hashValue) > 0 {
						hash = append(hash, "sha256-"+hashValue)
					}
				}
			}
			continue
		}
	}

	if len(hash) == 0 {
		panic(fmt.Sprintf("ERROR: rule with canonicalName %s and ModuleKey %s has no hash value", rule.CanonicalName, rule.ModuleKey))
	}

	// dedupe hashes
	hashSet := make(map[string]struct{}, len(hash))
	uniqueHashes := make([]string, 0, len(hash))
	for _, hashValue := range hash {
		if _, ok := hashSet[hashValue]; !ok {
			uniqueHashes = append(uniqueHashes, hashValue)
			hashSet[hashValue] = struct{}{}
		}
	}
	hash = uniqueHashes

	if urls == nil {
		panic(fmt.Sprintf("ERROR: No urls found in attributes for module with canonicalName %s and moduleKey %s\n", rule.CanonicalName, rule.ModuleKey))
	}
	purl, err := processUrls(urls)
	// This should never trigger but is included in case I've misunderstood things
	if err != nil {
		panic(fmt.Errorf("ERROR: not able to construct PURL for module with canonicalName %s and moduleKey %s\n%w", rule.CanonicalName, rule.ModuleKey, err))
	}
	props = []sbomgen.SbomProperty{{Name: "grpc:bazel:repo_rule", Value: rule.RepoRuleName}}

	externalRefs = make([]sbomgen.SbomExternalRef, 0, len(urls))
	// Each ref gets the same set of hashes: if there are multiple hashes,
	// these just reflect different hashing algorithms.
	for _, url := range urls {
		sbomExtRef := sbomgen.SbomExternalRef{Url: url, Type: "source-distribution", Hashes: hash}
		upstream, isMirror := mirrorOf(url)
		if isMirror {
			sbomExtRef.Comment = "mirror of " + upstream
		}
		externalRefs = append(externalRefs, sbomExtRef)
	}

	return purl, externalRefs, hash, props
}

func getRepoUrl(urlObject packageurl.PackageURL) (string, error) {
	if urlObject.Type == "generic" {
		return "", errors.New("PURL has generic type")
	}
	repoUrl := "https://"
	// if urlObject.Type == "gitlab" {
	//   repoUrl += "gitlab.com/"
	// } else if urlObject.Type == "bitbucket" {
	//   repoUrl += "bitbucket.org/"
	// } else
	if urlObject.Type == "github" {
		repoUrl += "github.com/"
	} else {
		return "", errors.New("PURL has unrecognized type " + urlObject.Type)
	}
	repoUrl += urlObject.Namespace + "/" + urlObject.Name
	return repoUrl, nil
}

// CPEs

func cpeEscape(component string) string {
	return cpeSpecialChars.ReplaceAllStringFunc(
		strings.ToLower(component), func(c string) string { return `\` + c },
	)
}

func constructCpe(product cpeProduct, version string) string {
	vendor, prod, targetSw := cpeEscape(product.Vendor), cpeEscape(product.Product), cpeEscape(product.TargetSw)
	if version != "*" {
		version = cpeEscape(version)
	}
	cpe := fmt.Sprintf("cpe:%s:a:%s:%s:%s:*:*:*:*:", cpeVersion, vendor, prod, version)
	if targetSw != "" {
		cpe += targetSw + ":"
	} else {
		cpe += "*:"
	}
	cpe += "*:*"
	return cpe

}

func lookupCpe(cpeKey string) (cpe cpeProduct, acceptable bool, err error) {
	if cpeValue, ok := cpeProductsNvdListed[cpeKey]; ok {
		return cpeValue, true, nil
	}
	cpeValue, ok := cpeProductsCveListed[cpeKey]
	if ok {
		if acceptCveCpes {
			return cpeValue, true, nil
		}
		return cpeValue, false, nil
	}
	if cpeValue, ok := cpeOmitted[cpeKey]; ok {
		return cpeValue, false, nil
	} else {
		return cpeProduct{}, false, fmt.Errorf("ERROR: %s not found in CPE tables", cpeKey)
	}

}

// hash versions should be resolved prior to this, as well as any other
// processing of dep.Version and dep.InferredVersion should store the processed
// version dep.Purl must be constructed prior addCpe only populates dep.Cpe if
// we have a valid version (dep.InferredVersion if that's populated) if the
// version can't be resolved, we fall back to `*` for the version, which will
// lead to false positives for CVEs (which is probably better than false
// negatives) otherwise it populates dep.FakeCpe.
func addCpe(dep *sbomgen.SbomDep) error {
	// CPE format for present purposes: cpe:<cpe_version>:<part>:<vendor>:<product>:<version>
	// the full format is followed by
	// :<update>:<edition>:<language>:<sw_edition>:<target_sw>:<target_hw>:<other>
	packUrl, err := packageurl.FromString(dep.Purl)
	if err != nil {
		return err
	}
	var version string
	switch {
	case dep.InferredVersion != "":
		version = dep.InferredVersion
	case cpeVersionPattern.MatchString(dep.Version):
		version = dep.Version
	default:
		version = packUrl.Version
	}
	typeName, namespace, name := packUrl.Type, packUrl.Namespace, packUrl.Name
	cpeLookup := typeName
	if namespace != "" {
		cpeLookup += "/" + namespace
	}
	cpeLookup += "/" + name
	version = versionPrefix.ReplaceAllString(version, "${1}")
	if version == "" {
		version = "*"
	}
	if cpeValue, ok, err := lookupCpe(cpeLookup); ok && err == nil {
		dep.Cpe = constructCpe(cpeValue, version)
		return nil
	} else if err == nil {
		dep.FakeCpe = constructCpe(cpeValue, version)
		return nil
	} else {
		return err
	}
}

// coordinating additional sbomdep metadata

func isExtensionDep(moduleKey string) bool {
	for prefix := range maps.Values(extensionPrefixes) {
		prefix += ":"
		if strings.HasPrefix(moduleKey, prefix) {
			return true
		}
	}
	return false
}

// errors propagated to completeDepMetadata are handled via panic
// non-fatal errors are instead logged to stderr by functions called by completeDepMetadata
func completeDepMetadata(dep *sbomgen.SbomDep, command commandRunner) {
	if !isExtensionDep(dep.Key) {
		args := []string{"mod", "show_repo", "--output=streamed_jsonproto"}
		if !includeDevDependencies {
			args = append(args, "--ignore_dev_dependency")
		}
		args = append(args, dep.Key)

		stdoutBytes, stderrBytes, err := command(workingDir, "bazel", args...)
		commandString := "bazel " + strings.Join(args, " ")
		if errMsg, ok := validateBazelErrors(stderrBytes); !ok {
			panic(fmt.Sprintf("ERROR: encountered fatal error running `%s`:\n%s", commandString, errMsg))
		}
		if err := validateExitError(err, stdoutBytes, stderrBytes, commandString); err != nil {
			panic(err)
		}

		rule := repoRule{}
		if err := json.Unmarshal(stdoutBytes, &rule); err != nil {
			panic(err)
		}
		dep.Purl, dep.ExternalReferences, dep.Hash, dep.Properties = getPurl(rule)
		urlObject, err := packageurl.FromString(dep.Purl)
		if err != nil {
			dep.InferredVersion = "*"
		}
		purlVersion := urlObject.Version

		// check if dep.Version isn't set, but purlVersion also isn't a hash
		// and infer the version from purlVersion
		// note that purlVersion is assumed to be a valid CPE version if it isn't a hash
		bazelVersionMatch := cpeVersionPattern.MatchString(dep.Version)
		purlVersionMatch := cpeVersionPattern.MatchString(purlVersion)
		if bazelVersionMatch || purlVersionMatch {
			if !bazelVersionMatch && purlVersionMatch {
				dep.InferredVersion = versionPrefix.ReplaceAllString(purlVersion, "${1}")
			}
		} else if match := hashPattern.MatchString(purlVersion); match {
			// Note that if git isn't able to find a version based on the hash,
			// dep.InferredVersion gets `*` and this is used for the CPE version
			repoUrl, err := getRepoUrl(urlObject)
			if err != nil {
				dep.InferredVersion = "*"
			} else {
				versionFromHash, err := hashToVersion(purlVersion, repoUrl, command, dep.Key)
				if err != nil {
					dep.InferredVersion = "*"
				} else {
					dep.InferredVersion = versionPrefix.ReplaceAllString(versionFromHash, "${1}")
				}
			}
		} else {
			dep.InferredVersion = "*"
		}
	} else {
		extensionType, _, found := strings.Cut(dep.Key, ":")
		if !found {
			panic("ERROR: invalid module key encountered trying to process extension dependencies")
		}
		err := extensionHandlers[extensionType](dep)
		if err != nil {
			panic(err)
		}
	}

	if err := addCpe(dep); err != nil {
		panic(fmt.Errorf("ERROR: failure handling CPE for %s with error: %w", dep.Key, err))
	}
	// dep.Key is guaranteed to be unique, unlike PURLs
	dep.BomRef = dep.Key
	dep.Type = "library"
}
