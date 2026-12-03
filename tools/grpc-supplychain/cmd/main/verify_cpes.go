// verify_cpes.go
//
// This file is for using the --verify_cpes flag.

package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"net"
	"net/http"
	"net/url"
	"os"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	nvdCpeAPI = "https://services.nvd.nist.gov/rest/json/cpes/2.0"
	nvdCveAPI = "https://services.nvd.nist.gov/rest/json/cves/2.0"
)

type nvdCpeResponse struct {
	TotalResults int `json:"totalResults"`
	Products     []struct {
		Cpe struct {
			CpeName    string `json:"cpeName"`
			Deprecated bool   `json:"deprecated"`
		} `json:"cpe"`
	} `json:"products"`
}

type productType string

const (
	nvdListed productType = "NVD"
	cveListed productType = "CVE"
	omitted   productType = "OMITTED"
)

type cpeCheck struct {
	Key           string
	MatchString   string
	Found         bool
	ProductType   productType
	InCveData     bool // and not in NVD dictionary
	AllDeprecated bool
	Err           error
}

type nvdLimiter struct {
	tick       *time.Ticker
	inFlight   chan struct{} // semaphore
	mu         sync.Mutex
	pauseUntil time.Time
}

func newNvdLimiter(interval time.Duration, maxInFlight int) *nvdLimiter {
	return &nvdLimiter{tick: time.NewTicker(interval), inFlight: make(chan struct{}, maxInFlight)}
}

func (limiter *nvdLimiter) stop() { limiter.tick.Stop() }

func (limiter *nvdLimiter) wait() {
	for {
		<-limiter.tick.C
		limiter.mu.Lock()
		remaining := time.Until(limiter.pauseUntil)
		limiter.mu.Unlock()
		if remaining <= 0 {
			return
		}
		time.Sleep(remaining)
	}
}

func (limiter *nvdLimiter) pause(d time.Duration) {
	limiter.mu.Lock()
	defer limiter.mu.Unlock()
	if t := time.Now().Add(d); t.After(limiter.pauseUntil) {
		limiter.pauseUntil = t
	}
}

func retryDelay(resp *http.Response) time.Duration {
	if s := resp.Header.Get("Retry-After"); s != "" {
		if secs, err := strconv.Atoi(s); err == nil && secs > 0 {
			return time.Duration(secs) * time.Second
		}
	}
	return 30 * time.Second // NVD limits apply per rolling 30s window
}

// perform a GET against the NVD API, retrying with rate-limited responses
// note that Cloudflare answers 429, but the NVD documents 403
func nvdGet(client *http.Client, limiter *nvdLimiter, rawUrl, apiKey string) (*http.Response, error) {
	const maxAttempts = 3
	for attempt := 1; ; attempt++ {
		limiter.wait()
		req, err := http.NewRequest(http.MethodGet, rawUrl, nil)
		if err != nil {
			return nil, err
		}
		if apiKey != "" {
			req.Header.Set("apiKey", apiKey)
		}
		limiter.inFlight <- struct{}{} // block while maxInFlight requests outstanding
		resp, err := client.Do(req)
		<-limiter.inFlight
		if err != nil {
			var netErr net.Error
			if errors.As(err, &netErr) && netErr.Timeout() && attempt < maxAttempts {
				limiter.pause(10 * time.Second) // NVD is overloaded
				continue
			}
			return nil, err
		}
		// we get 502/503/504 when the NVD is overloaded
		retryable := resp.StatusCode == http.StatusTooManyRequests || resp.StatusCode == http.StatusForbidden || resp.StatusCode >= 500
		if retryable && attempt < maxAttempts {
			limiter.pause(retryDelay(resp))
			resp.Body.Close()
			continue
		}
		if resp.StatusCode != http.StatusOK {
			resp.Body.Close()
			if apiKey == "" {
				return nil, fmt.Errorf("NVD returned %s (set NVD_API_KEY)", resp.Status)
			}
			return nil, fmt.Errorf("NVD returned %s", resp.Status)
		}
		return resp, nil
	}
}

func queryNvd(client *http.Client, limiter *nvdLimiter, baseUrl, apiKey, match string) (found, allDeprecated bool, err error) {
	q := url.Values{"cpeMatchString": {match}, "resultsPerPage": {"100"}}
	resp, err := nvdGet(client, limiter, baseUrl+"?"+q.Encode(), apiKey)
	if err != nil {
		return false, false, err
	}
	defer resp.Body.Close()
	var body nvdCpeResponse
	if err := json.NewDecoder(resp.Body).Decode(&body); err != nil {
		return false, false, err
	}
	if body.TotalResults == 0 {
		return false, false, nil
	}
	for _, product := range body.Products {
		if !product.Cpe.Deprecated {
			return true, false, nil
		}
	}
	return true, true, nil
}

// queryNvdCves reports whether any CVE configuration uses match, even when the
// CPE dictionary has no entry for it (common for range-only configurations).
func queryNvdCves(client *http.Client, limiter *nvdLimiter, baseUrl, apiKey, match string) (bool, error) {
	q := url.Values{"virtualMatchString": {match}, "resultsPerPage": {"1"}}
	resp, err := nvdGet(client, limiter, baseUrl+"?"+q.Encode(), apiKey)
	if err != nil {
		return false, err
	}
	defer resp.Body.Close()
	var body struct {
		TotalResults int `json:"totalResults"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&body); err != nil {
		return false, err
	}
	return body.TotalResults > 0, nil
}

type cpeJob struct {
	Key     string
	Product cpeProduct
	Type    productType
}

func cpeJobs(productsNvd, productsCve, productsOmitted map[string]cpeProduct) []cpeJob {
	var jobs []cpeJob
	add := func(products map[string]cpeProduct, t productType) {
		for _, key := range slices.Sorted(maps.Keys(products)) {
			jobs = append(jobs, cpeJob{Key: key, Product: products[key], Type: t})
		}
	}
	add(productsNvd, nvdListed)
	add(productsCve, cveListed)
	add(productsOmitted, omitted)
	return jobs
}

func checkCpe(client *http.Client, limiter *nvdLimiter, cpeBaseUrl, cveBaseUrl, apiKey string, job cpeJob) cpeCheck {
	match := "cpe:" + cpeVersion + ":a:" + cpeEscape(job.Product.Vendor) + ":" + cpeEscape(job.Product.Product)
	res := cpeCheck{Key: job.Key, MatchString: match, ProductType: job.Type}
	res.Found, res.AllDeprecated, res.Err = queryNvd(client, limiter, cpeBaseUrl, apiKey, match)
	if !res.Found && res.Err == nil {
		res.InCveData, res.Err = queryNvdCves(client, limiter, cveBaseUrl, apiKey, match)
		if res.InCveData {
			res.Found = true
		}
	}
	return res
}

func verifyCpeProducts(
	client *http.Client,
	limiter *nvdLimiter,
	cpeBaseUrl, cveBaseUrl, apiKey string,
	jobs []cpeJob) []chan cpeCheck {
	results := make([]chan cpeCheck, len(jobs))
	for i, job := range jobs {
		results[i] = make(chan cpeCheck, 1)
		go func() {
			results[i] <- checkCpe(client, limiter, cpeBaseUrl, cveBaseUrl, apiKey, job)
		}()
	}
	return results
}

func cpeStatus(resp cpeCheck) (status string, ok bool) {
	switch {
	case resp.Err != nil:
		return "ERROR: " + resp.Err.Error(), false
	case resp.Found && !resp.InCveData:
		status, ok = "NVD", resp.ProductType == nvdListed
	case resp.InCveData:
		status, ok = "CVE-ONLY", resp.ProductType == cveListed
	default:
		status, ok = "MISSING", resp.ProductType == omitted
	}
	if resp.AllDeprecated {
		status = "WARNING: DEPRECATED"
	}
	return status, ok
}

func checkNvdApiKey(client *http.Client, apiKey string) error {
	// it shouldn't matter if the CPE for gevent changes, since even if it's
	// not found we should get http.StatusOK
	q := url.Values{"cpeMatchString": {"cpe:2.3:a:gevent:gevent"}, "resultsPerPage": {"1"}}
	req, err := http.NewRequest(http.MethodGet, nvdCpeAPI+"?"+q.Encode(), nil)
	if err != nil {
		return err
	}
	req.Header.Set("apiKey", apiKey)
	resp, err := client.Do(req)
	if err != nil {
		return fmt.Errorf("couldn't reach the NVD to check NVD_API_KEY: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode == http.StatusOK {
		return nil
	}
	if msg := resp.Header.Get("message"); msg != "" {
		return fmt.Errorf("NVD rejected NVD_API_KEY: %s (%s)", msg, resp.Status)
	}
	return fmt.Errorf("NVD returned %s while checking NVD_API_KEY", resp.Status)
}

// return codes:
// 0 = all CPEs in the right category
// 1 = at least one CPE is misclassified
// 2 = encountered error interfacing with NVD API
// 3 = API key provided, but invalid
func runVerifyCpes() int {
	apiKey := os.Getenv("NVD_API_KEY")
	client := &http.Client{Timeout: 30 * time.Second}
	if apiKey == "" {
		fmt.Fprintln(os.Stderr, "WARNING: to speed this up, set an API key with env variable NVD_API_KEY")
	} else {
		// verify that the API is valid, and fail loudly with custom error code if not
		if err := checkNvdApiKey(client, apiKey); err != nil {
			fmt.Fprintln(os.Stderr, err.Error())
			if strings.HasPrefix(err.Error(), "NVD rejected NVD_API_KEY") {
				return 3
			}
			return 2
		}
	}
	interval := 6500 * time.Millisecond // 5 requests each 30s without a key
	if apiKey != "" {
		interval = 700 * time.Millisecond // 50 per 30s with a key
	}
	limiter := newNvdLimiter(interval, 4)
	defer limiter.stop()

	jobs := cpeJobs(cpeProductsNvdListed, cpeProductsCveListed, cpeOmitted)
	failed := false

	// the way this is used assumes that any error propogated via
	// cpeCheck.Err is an error interfacing with the NVD API
	nvdError := false

	for _, result := range verifyCpeProducts(client, limiter, nvdCpeAPI, nvdCveAPI, apiKey, jobs) {
		r := <-result
		status, ok := cpeStatus(r)
		statusMark := "✓"
		errMsg := ""
		if !ok {
			statusMark = "✗"
			failed = true
			if r.Err != nil {
				nvdError = true
				errMsg = r.Err.Error()
			}
		}
		outputLine := fmt.Sprintf("%s %-12s %-35s %s", statusMark, status, r.Key, r.MatchString)
		fmt.Println(outputLine)
		if !ok {
			fmt.Fprintln(os.Stderr, outputLine)
		}
		if errMsg != "" {
			fmt.Fprintf(os.Stderr, "ERROR: %s", errMsg)
		}
	}
	if failed {
		fmt.Fprintln(os.Stderr, "ERROR: CPE string missing or misclassified, see logs")
		return 1
	}
	if nvdError {
		fmt.Fprintln(os.Stderr, "ERROR: encountered error connecting to the NVD API, see logs")
		return 2
	}
	return 0
}
