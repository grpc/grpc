// cpe_lookup.go
//
// This file contains data for resolving CPEs from PURL data.

package main

type cpeProduct struct{ Vendor, Product, TargetSw string }

// Keyed by purl type/namespace/name. Only packages tracked in the NVD belong here.
// anything absent should have no CPE.
// These can be looked up at https://nvd.nist.gov/products/cpe/search
var cpeProductsNvdListed = map[string]cpeProduct{
	// Verified with --verify_cpes
	"generic/bzip2": {Vendor: "bzip", Product: "bzip2"},
	"generic/gawk":  {Vendor: "fossies", Product: "gawk"}, // this has 'fossies' in NVD, which really should be 'gnu'

	"github/abseil/abseil-cpp":                {Vendor: "abseil", Product: "common_libraries"},
	"github/google/boringssl":                 {Vendor: "google", Product: "boringssl"},
	"github/c-ares/c-ares":                    {Vendor: "c-ares", Product: "c-ares"},
	"github/protocolbuffers/protobuf":         {Vendor: "google", Product: "protobuf"},
	"github/madler/zlib":                      {Vendor: "zlib", Product: "zlib"},
	"github/curl/curl":                        {Vendor: "haxx", Product: "curl"},
	"github/openssl/openssl":                  {Vendor: "openssl", Product: "openssl"},
	"github/open-telemetry/opentelemetry-cpp": {Vendor: "opentelemetry", Product: "opentelemetry", TargetSw: "c++"},
	"github/tukaani-project/xz":               {Vendor: "tukaani", Product: "xz"},
	"github/facebook/zstd":                    {Vendor: "facebook", Product: "zstandard"},
	"github/lz4/lz4":                          {Vendor: "lz4_project", Product: "lz4"},
	"github/google/brotli":                    {Vendor: "google", Product: "brotli"},
	"github/mbed-tls/mbedtls":                 {Vendor: "arm", Product: "mbed_tls"},
	"github/jbeder/yaml-cpp":                  {Vendor: "yaml-cpp_project", Product: "yaml-cpp"},
	"github/tencent/rapidjson":                {Vendor: "tencent", Product: "rapidjson"},
	"github/civetweb/civetweb":                {Vendor: "civetweb_project", Product: "civetweb"},
	"github/google/flatbuffers":               {Vendor: "google", Product: "flatbuffers"},
	"github/google/snappy":                    {Vendor: "google", Product: "snappy"},
	"github/open-source-parsers/jsoncpp":      {Vendor: "jsoncpp_project", Product: "jsoncpp"},
	"github/nlohmann/json":                    {Vendor: "nlohmann", Product: "json"},
}

// CPEs only given in CVE (not in NVD proper)
var cpeProductsCveListed = map[string]cpeProduct{
}

// Dependencies not in the NVD (or at least, not there with correct data)
// are included here with reasonable vendor, product.
// These were verified to have no CPE as of 2026-11-23.
// Note that running verify_cpes MAY catch these if the get added to the NVD,
// but is not terribly likely to do so, since this will only happen if the
// vendor and product below actually match what gets added.
var cpeOmitted = map[string]cpeProduct{
	// Bazel rule sets and build tooling
	"github/aspect-build/rules_esbuild":              {Vendor: "aspect-build", Product: "rules_esbuild"},
	"github/aspect-build/rules_js":                   {Vendor: "aspect-build", Product: "rules_js"},
	"github/aspect-build/rules_ts":                   {Vendor: "aspect-build", Product: "rules_ts"},
	"github/bazel-contrib/bazel-gazelle":             {Vendor: "bazel-contrib", Product: "bazel-gazelle"},
	"github/bazel-contrib/bazel-lib":                 {Vendor: "bazel-contrib", Product: "bazel-lib"},
	"github/bazel-contrib/bazel_features":            {Vendor: "bazel-contrib", Product: "bazel_features"},
	"github/bazel-contrib/googleapis-rules-registry": {Vendor: "bazel-contrib", Product: "googleapis-rules-registry"},
	"github/bazel-contrib/jq.bzl":                    {Vendor: "bazel-contrib", Product: "jq.bzl"},
	"github/bazel-contrib/rules_go":                  {Vendor: "bazel-contrib", Product: "rules_go"},
	"github/bazel-contrib/rules_jvm_external":        {Vendor: "bazel-contrib", Product: "rules_jvm_external"},
	"github/bazel-contrib/rules_nodejs":              {Vendor: "bazel-contrib", Product: "rules_nodejs"},
	"github/bazel-contrib/rules_perl":                {Vendor: "bazel-contrib", Product: "rules_perl"},
	"github/bazel-contrib/rules_python":              {Vendor: "bazel-contrib", Product: "rules_python"},
	"github/bazel-contrib/supply-chain":              {Vendor: "bazel-contrib", Product: "supply-chain"},
	"github/bazel-contrib/tar.bzl":                   {Vendor: "bazel-contrib", Product: "tar.bzl"},
	"github/bazel-contrib/yq.bzl":                    {Vendor: "bazel-contrib", Product: "yq.bzl"},
	"github/bazelbuild/apple_support":                {Vendor: "bazelbuild", Product: "apple_support"},
	"github/bazelbuild/bazel-skylib":                 {Vendor: "bazelbuild", Product: "bazel-skylib"},
	"github/bazelbuild/bazel-toolchains":             {Vendor: "bazelbuild", Product: "bazel-toolchains"},
	"github/bazelbuild/bazel-worker-api":             {Vendor: "bazelbuild", Product: "bazel-worker-api"},
	"github/bazelbuild/platforms":                    {Vendor: "bazelbuild", Product: "platforms"},
	"github/bazelbuild/rules_android":                {Vendor: "bazelbuild", Product: "rules_android"},
	"github/bazelbuild/rules_apple":                  {Vendor: "bazelbuild", Product: "rules_apple"},
	"github/bazelbuild/rules_cc":                     {Vendor: "bazelbuild", Product: "rules_cc"},
	"github/bazelbuild/rules_java":                   {Vendor: "bazelbuild", Product: "rules_java"},
	"github/bazelbuild/rules_kotlin":                 {Vendor: "bazelbuild", Product: "rules_kotlin"},
	"github/bazelbuild/rules_license":                {Vendor: "bazelbuild", Product: "rules_license"},
	"github/bazelbuild/rules_pkg":                    {Vendor: "bazelbuild", Product: "rules_pkg"},
	"github/bazelbuild/rules_proto":                  {Vendor: "bazelbuild", Product: "rules_proto"},
	"github/bazelbuild/rules_rust":                   {Vendor: "bazelbuild", Product: "rules_rust"},
	"github/bazelbuild/rules_shell":                  {Vendor: "bazelbuild", Product: "rules_shell"},
	"github/bazelbuild/rules_swift":                  {Vendor: "bazelbuild", Product: "rules_swift"},
	"github/bazelbuild/stardoc":                      {Vendor: "bazelbuild", Product: "stardoc"},
	"github/cython/cython":                           {Vendor: "cython", Product: "cython"},
	"github/fmeum/googleapis-rules-registry":         {Vendor: "fmeum", Product: "googleapis-rules-registry"},     // googleapis-{cc,go,grpc-cc,java,python}
	"github/grailbio/bazel-compilation-database":     {Vendor: "grailbio", Product: "bazel-compilation-database"}, // NOTE: no longer maintained
	"github/jvolkman/toml.bzl":                       {Vendor: "jvolkman", Product: "toml.bzl"},
	"github/pybind/pybind11_bazel":                   {Vendor: "pybind", Product: "pybind11_bazel"},
	"github/robolectric/robolectric-bazel":           {Vendor: "robolectric", Product: "robolectric-bazel"}, // rules_robolectric

	// Proto and API definitions only
	"github/bufbuild/protoc-gen-validate":            {Vendor: "bufbuild", Product: "protoc-gen-validate"},
	"github/census-instrumentation/opencensus-proto": {Vendor: "census-instrumentation", Product: "opencensus-proto"},
	"github/cncf/xds":                                {Vendor: "cncf", Product: "xds"},
	"github/envoyproxy/data-plane-api":               {Vendor: "envoyproxy", Product: "data-plane-api"}, // envoy_api
	"github/google/cel-spec":                         {Vendor: "google", Product: "cel-spec"},
	"github/googleapis/googleapis":                   {Vendor: "googleapis", Product: "googleapis"},
	"github/grpc/grpc-proto":                         {Vendor: "grpc", Product: "grpc-proto"},
	"github/open-telemetry/opentelemetry-proto":      {Vendor: "opentelemetry", Product: "opentelemetry-proto"},
	"github/openzipkin/zipkin-api":                   {Vendor: "openzipkin", Product: "zipkin-api"},

	// Google products without a CPE
	"github/abseil/abseil-py":                      {Vendor: "abseil", Product: "abseil-py"},
	"github/cel-expr/cel-c":                        {Vendor: "cel-expr", Product: "cel-c"},
	"github/census-instrumentation/opencensus-cpp": {Vendor: "census-instrumentation", Product: "opencensus-cpp"},
	"github/google/benchmark":                      {Vendor: "google", Product: "benchmark"},
	"github/google/crc32c":                         {Vendor: "google", Product: "crc32c"},
	"github/google/fuzztest":                       {Vendor: "google", Product: "fuzztest"},
	"github/google/googletest":                     {Vendor: "google", Product: "googletest"},
	"github/google/highwayhash":                    {Vendor: "google", Product: "highwayhash"},
	"github/google/re2":                            {Vendor: "google", Product: "re2"},
	"github/google/riegeli":                        {Vendor: "google", Product: "riegeli"},
	"github/googleapis/google-cloud-cpp":           {Vendor: "google", Product: "google-cloud-cpp"},
	"github/googlecloudplatform/autosharding":      {Vendor: "googlecloudplatform", Product: "autosharding"},

	// Other libraries with no CPE
	"generic/libpfm":                     {Vendor: "perfmon2", Product: "libpfm"},
	"github/apple/swift-argument-parser": {Vendor: "apple", Product: "swift-argument-parser"},
	"github/jupp0r/prometheus-cpp":       {Vendor: "prometheus-cpp_project", Product: "prometheus-cpp"},
	"github/opentracing/opentracing-cpp": {Vendor: "opentracing", Product: "opentracing-cpp"},
	"github/python/typing_extensions":    {Vendor: "python", Product: "typing-extensions"},

}
