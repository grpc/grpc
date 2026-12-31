package sbomgen

import (
	"fmt"
	"io"
	"os"
	"slices"
	"strings"
	"time"

	cdx "github.com/CycloneDX/cyclonedx-go"
)

var cyclonedxVersion = cdx.SpecVersion1_6

func WriteCdxBom(root SbomDep, depMap map[string]SbomDep, metadata BomMetadata, path string) (err error) {
	bom, err := getCdxBom(root, depMap, metadata)
	if err != nil {
		return err
	}
	// Allow writing to STDOUT if path = ""
	var writer io.Writer = os.Stdout
	if path != "" {
		file, err := os.Create(path)
		if err != nil {
			return err
		}
		defer func() {
			if closeErr := file.Close(); err == nil {
				err = closeErr
			}
		}()
		writer = file
	}

	enc := cdx.NewBOMEncoder(writer, cdx.BOMFileFormatJSON)
	enc.SetPretty(true)
	return enc.Encode(bom)
}

func getCdxBom(root SbomDep, depMap map[string]SbomDep, metadata BomMetadata) (bom *cdx.BOM, err error) {
	// check for duplicate and empty BomRefs up front
	bomrefSet := make(map[string]struct{}, len(depMap)+1)
	keyToRef := make(map[string]string, len(depMap)+1)

	if root.BomRef == "" {
		return nil, fmt.Errorf("ERROR: found empty BomRef for root with key %s", root.Key)
	}
	bomrefSet[root.BomRef] = struct{}{}
	keyToRef[root.Key] = root.BomRef

	for _, sbomDep := range depMap {
		if sbomDep.BomRef == "" {
			return nil, fmt.Errorf("ERROR: found empty BomRef for dependency with key %s", sbomDep.Key)
		}
		if _, found := bomrefSet[sbomDep.BomRef]; found {
			return nil, fmt.Errorf("ERROR: found duplicates BomRef strings for BomRef %s for dependency with key %s", sbomDep.BomRef, sbomDep.Key)
		}
		bomrefSet[sbomDep.BomRef] = struct{}{}
		keyToRef[sbomDep.Key] = sbomDep.BomRef
	}
	bomrefSet = nil
	bom = cdx.NewBOM()
	bom.SpecVersion = cyclonedxVersion
	sbomDeps := make([]SbomDep, len(depMap))
	i := 0
	for _, sbomDep := range depMap {
		sbomDeps[i] = sbomDep
		i++
	}
	slices.SortFunc(sbomDeps, func(a, b SbomDep) int {
		if a.BomRef == b.BomRef {
			return 0
		}
		if a.BomRef < b.BomRef {
			return -1
		}
		return 1
	})
	components := make([]cdx.Component, 0, len(sbomDeps))
	for _, sbomDep := range sbomDeps {
		components = append(components, makeCdxComponent(sbomDep))
	}
	bom.Components = &components

	dependencies := make([]cdx.Dependency, 0, len(sbomDeps)+1)

	for _, sbomDep := range append([]SbomDep{root}, sbomDeps...) {
		dependsOn := make([]string, 0, len(sbomDep.DependsOn))
		for _, childKey := range sbomDep.DependsOn {
			childRef, ok := keyToRef[childKey]
			if !ok {
				return nil, fmt.Errorf("ERROR: dep %s depends on unknown key %s", sbomDep.Key, childKey)
			}
			dependsOn = append(dependsOn, childRef)
		}
		slices.Sort(dependsOn)
		// slices.Compact might be unnecessary
		dependsOn = slices.Compact(dependsOn)
		dependencies = append(dependencies, cdx.Dependency{Ref: sbomDep.BomRef, Dependencies: &dependsOn})
	}
	bom.Dependencies = &dependencies

	rootComponent := makeCdxComponent(root)
	bom.Metadata = makeCdxMetadata(metadata, rootComponent)
	return bom, nil
}

func makeCdxMetadata(metadata BomMetadata, root cdx.Component) *cdx.Metadata {
	return &cdx.Metadata{
		Timestamp: metadata.Timestamp.UTC().Format(time.RFC3339),
		Tools: &cdx.ToolsChoice{
			Components: &[]cdx.Component{{
				Type:    cdx.ComponentTypeApplication,
				Name:    metadata.ToolName,
				Version: metadata.ToolVersion,
			}},
		},
		Component: &root,
	}
}

func toCdxHash(hash string, key string) cdx.Hash {

	alg, hexHash, found := strings.Cut(hash, "-")
	if !found {
		panic(fmt.Sprintf("ERROR: unexpected format for hash value %s for dep %s", hash, key))
	}
	switch alg {
	case "sha256":
		return cdx.Hash{Algorithm: cdx.HashAlgoSHA256, Value: hexHash}
	case "sha1":
		return cdx.Hash{Algorithm: cdx.HashAlgoSHA1, Value: hexHash}
	case "sha384":
		return cdx.Hash{Algorithm: cdx.HashAlgoSHA384, Value: hexHash}
	case "sha512":
		return cdx.Hash{Algorithm: cdx.HashAlgoSHA512, Value: hexHash}
	case "md5":
		return cdx.Hash{Algorithm: cdx.HashAlgoMD5, Value: hexHash}
	case "blake3":
		return cdx.Hash{Algorithm: cdx.HashAlgoBlake3, Value: hexHash}
	default:
		panic(fmt.Sprintf("ERROR: unexpected algorithm %s for dep %s", alg, key))
	}
}

func makeCdxComponent(dep SbomDep) cdx.Component {
	version := dep.Version
	// for CycloneDX format, we want to use Bazel versioning over
	// a wildcard, even if scanners can't process it.
	if dep.InferredVersion != "" && dep.InferredVersion != "*" {
		version = dep.InferredVersion
	}

	component := cdx.Component{
		BOMRef:      dep.BomRef,
		Type:        cdx.ComponentType(dep.Type),
		Name:        dep.Name,
		Description: dep.Description,
		Version:     version,
		CPE:         dep.Cpe,
		PackageURL:  dep.Purl,
	}

	// we only want to populate cdx.Hashes if we were able to pin down a
	// single hash value (for a given algorithm) for the build artifact,
	// which will usually not be the case e.g. for pip dependencies
	if len(dep.Hash) == 1 {
		component.Hashes = &[]cdx.Hash{toCdxHash(dep.Hash[0], dep.Key)}
	}
	if len(dep.ExternalReferences) > 0 {
		externalReferences := make([]cdx.ExternalReference, 0, len(dep.ExternalReferences))
		for _, extRef := range dep.ExternalReferences {
			ref := cdx.ExternalReference{URL: extRef.Url}
			// We expect "source-distribution" for many bazel deps, which is valid in
			// CycloneDX 1.6 but not built into cdx.
			// We can however just cast the string to cdx.ExternalReferenceType.
			if extRef.Type == "" {
				panic(fmt.Sprintf("ERROR: encountered external reference with type %+v for dep %s", extRef, dep.Key))
			} else {
				ref.Type = cdx.ExternalReferenceType(extRef.Type)
			}
			if len(extRef.Hashes) > 0 {
				refHashes := make([]cdx.Hash, 0, len(extRef.Hashes))
				for _, hash := range extRef.Hashes {
					refHashes = append(refHashes, toCdxHash(hash, dep.Key))
				}
				ref.Hashes = &refHashes
			}
			ref.Comment = extRef.Comment
			externalReferences = append(externalReferences, ref)
		}
		component.ExternalReferences = &externalReferences
	}

	var properties []cdx.Property
	for _, prop := range dep.Properties {
		properties = append(properties, cdx.Property{Name: prop.Name, Value: prop.Value})
	}
	if len(properties) > 0 {
		component.Properties = &properties
	}

	// NOTE: if licenses get added, they need to be converted to CycloneDX format

	return component

}
