package main

// One program is both the origin ("serve") and the load driver (every other
// action), so all configurations see byte-identical responses and one key
// layout. Standard library only.
//
// Key layout (population N, ids 0..N-1, path /o/<8 digits>):
//   - every object has four tags in one "xkey" header, comma-separated:
//     a unique tag u<8 digits>, a tag g<7 digits> shared by ten consecutive
//     ids (id/10), a coverage tag, and "site";
//   - each block of 200 ids holds 20 groups of ten; a seeded shuffle of the
//     20 groups gives 1 group coverage tag c05, 2 groups c10, 5 groups c25,
//     10 groups c50 and the last 2 groups c00, which is never purged;
//   - the hot set is a seeded sample of the c00 keys.
// Every seeded stream is derived from -seed and a label naming the stream.
//
// Bodies are exactly -body-size bytes: a 64-byte line carrying the id and the
// origin version of each of the four tags, then a slice of one seeded random
// pool at an offset derived from that line. A response is valid only if the
// line names the requested id and the rest is byte-identical to the pool
// slice the line implies, so validation is one parse and one comparison.
//
// Freshness: a purge advances the tag's version at the origin, sends the
// purge, and only after the cache answers 200 records that version as
// acknowledged, here and at the origin (later driver processes load it). A
// GET is stale if any of its four versions is older than the acknowledged
// version read just before the GET was sent.

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"math/rand"
	"net"
	"net/http"
	"os"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

var (
	action          = flag.String("action", "", "serve|layout|fill|read|paced|closed|purge|purge-synthetic|purge-class-groups|probe-retention")
	listen          = flag.String("listen", "127.0.0.1:29181", "serve: data address")
	control         = flag.String("control", "127.0.0.1:29182", "origin control address")
	target          = flag.String("cache", "127.0.0.1:29180", "address GETs and purges go to (the cache, or the origin for capacity checks)")
	population      = flag.Int("population", 1000, "object ids are 0..population-1")
	seed            = flag.Int64("seed", 20261211, "")
	hotN            = flag.Int("hot", 20000, "hot set size, drawn from the c00 keys")
	hotLimit        = flag.Int("hot-limit", 0, "draw hot set only from c00 ids below this limit (0 = population)")
	extraTags       = flag.Int("extra-tags", 0, "append this many deterministic multi-scale unpurged tags per object")
	carriersLimit   = flag.Int("carriers-limit", 0, "purge: count carrier ids only below this limit (0 = population)")
	synthCount      = flag.Int("synthetic-count", 0, "purge-synthetic: number of distinct unrelated tags to purge")
	synthPrefix     = flag.String("synthetic-prefix", "z", "purge-synthetic: tag prefix")
	purgeClassGrp   = flag.String("purge-class-groups", "", "purge-class-groups: coverage class whose distinct group tags are purged")
	groupCovOut     = flag.String("group-cov-out", "", "layout: write compact per-group coverage digits ('0'..'4') to this file")
	stopFile        = flag.String("stop-file", "", "paced: stop issuing slots cleanly once this file exists")
	workers         = flag.Int("workers", 64, "fill/read/closed workers; paced read workers")
	fillFrom        = flag.Int("from", 0, "fill: first id")
	fillTo          = flag.Int("to", 0, "fill: one past the last id")
	set             = flag.String("set", "", "read: all|all-shuffled|hot|range:A:B|sample:A:B:K|class:cXX|notclass:cXX:K; paced/closed: uniform|hot")
	label           = flag.String("label", "", "names this process's seeded streams")
	rate            = flag.Float64("rate", 1000, "paced: offered GETs per second")
	startAt         = flag.Float64("start", 0, "paced/closed: unix time to begin")
	measureFrom     = flag.Float64("measure-from", 0, "paced/closed: unix time the measured window begins")
	endAt           = flag.Float64("end", 0, "paced/closed: unix time to stop issuing reads")
	lateMs          = flag.Float64("late-ms", 1, "paced: a GET sent this long after its slot is late")
	missMs          = flag.Float64("miss-ms", 1000, "paced: a slot this far behind when a worker could take it is missed, not sent")
	noRefill        = flag.Bool("no-refill", false, "purge: do not read the affected keys back afterwards")
	growMax         = flag.Int("grow-max", 8192, "paced: most read workers added while every worker is busy")
	mixRate         = flag.Float64("mix-rate", 0, "paced: group purges per second, each followed by a refill of its ten keys")
	mixOffset       = flag.Int("mix-offset", 0, "paced: index of the first group in the run's seeded group order")
	covPurgeAt      = flag.Float64("cov-purge-at", 0, "paced: unix time of the single coverage purge")
	covPurge        = flag.String("cov-purge", "", "paced: coverage tag to purge at -cov-purge-at")
	sideWorkers     = flag.Int("side-workers", 64, "paced: workers for group purges and their refills")
	refillWorkers   = flag.Int("refill-workers", 64, "paced: workers refilling after a coverage purge")
	outPath         = flag.String("out", "", "raw per-request records (40-byte little-endian, see README)")
	bitmapPath      = flag.String("bitmap", "", "read: write a bitmap of ids that returned a valid fresh response")
	idsOut          = flag.String("ids-out", "", "layout: write the hot set ids, one per line")
	purgeTimeout    = flag.Duration("purge-timeout", 600*time.Second, "time a purge may take, retries included")
	reqTimeout      = flag.Duration("req-timeout", 60*time.Second, "time a GET may take")
	urlPurge        = flag.Bool("url-purge", false, "replace group tag invalidation with ten native URL purges")
	purgeTags       = flag.String("tags", "", "purge: comma-separated tags, purged one after another; then each affected key is read once")
	fault           = flag.String("fault", "", "skip-purge: record purges as acknowledged without sending them (negative control)")
	allowXkey       = flag.Bool("allow-xkey", false, "accept an xkey response header (requests sent straight to the origin)")
	expectPurged    = flag.Bool("expect-purged", false, "require the cache's X-Purged count to equal the number of keys carrying the tag")
	fillRate        = flag.Float64("fill-rate", 0, "fill: fills started per second, 0 for as fast as the workers go")
	fillCountFailed = flag.Bool("fill-count-failed", false, "fill: count a request that ends in a transport error, a cut-off response or a non-200 status as a failed fetch instead of an error")
	guardMemGiB     = flag.Float64("guard-mem-gib", 0, "fill: stop issuing when host MemAvailable falls below this")
	guardDiskGiB    = flag.Float64("guard-disk-gib", 0, "fill: stop issuing when free space under -guard-path falls below this")
	guardPath       = flag.String("guard-path", "/store", "")
	bodyFlag        = flag.Int("body-size", 15000, "body bytes of every object, at least prefixLen")
)

// Set from -body-size before anything else runs.
var bodySize = 15000

const (
	prefixLen = 64
	poolSpan  = 1 << 20
)

var covName = [5]string{"c00", "c05", "c10", "c25", "c50"}

// Rank of a group in its block's shuffled order -> coverage class.
var covOfRank = [20]uint8{1, 2, 2, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 0, 0}

var (
	N        int
	groupCov []uint8
	hot      []int32
	pool     []byte
)

func streamSeed(l string) int64 {
	h := sha256.Sum256([]byte(fmt.Sprintf("%d/%s", *seed, l)))
	return int64(binary.LittleEndian.Uint64(h[:8]) & math.MaxInt64)
}

func splitmix(x uint64) uint64 {
	x += 0x9E3779B97F4A7C15
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9
	x = (x ^ (x >> 27)) * 0x94D049BB133111EB
	return x ^ (x >> 31)
}

func buildLayout(n int) {
	N = n
	ng := (n + 9) / 10
	groupCov = make([]uint8, ng)
	bs := uint64(streamSeed("blocks"))
	for b := 0; b*20 < ng; b++ {
		var perm [20]int
		for i := range perm {
			perm[i] = i
		}
		s := bs ^ (uint64(b) * 0xD1B54A32D192ED03)
		for i := 19; i > 0; i-- {
			s = splitmix(s)
			j := int(s % uint64(i+1))
			perm[i], perm[j] = perm[j], perm[i]
		}
		for rank, j := range perm {
			if g := b*20 + j; g < ng {
				groupCov[g] = covOfRank[rank]
			}
		}
	}
	hl := n
	if *hotLimit > 0 && *hotLimit < hl {
		hl = *hotLimit
	}
	reserved := []int32{}
	for id := 0; id < hl; id++ {
		if groupCov[id/10] == 0 {
			reserved = append(reserved, int32(id))
		}
	}
	h := min(*hotN, len(reserved))
	r := rand.New(rand.NewSource(streamSeed("hot")))
	for i := 0; i < h; i++ {
		j := i + r.Intn(len(reserved)-i)
		reserved[i], reserved[j] = reserved[j], reserved[i]
	}
	hot = reserved[:h]
	pool = make([]byte, poolSpan+bodySize)
	s := uint64(streamSeed("pool"))
	for i := 0; i+8 <= len(pool); i += 8 {
		s = splitmix(s)
		binary.LittleEndian.PutUint64(pool[i:], s)
	}
}

func classOf(id int) uint8 { return groupCov[id/10] }

func parseClass(t string) int {
	for i, c := range covName {
		if c == t {
			return i
		}
	}
	panic("unknown coverage tag " + t)
}

var extraTagScales = [8]int{1, 1, 10, 10, 100, 100, 1000, 1000}

func appendTags(b []byte, id int) []byte {
	b = append(b, 'u')
	b = appendDigits(b, uint64(id), 8)
	b = append(b, ",g"...)
	b = appendDigits(b, uint64(id/10), 7)
	b = append(b, ',')
	b = append(b, covName[classOf(id)]...)
	b = append(b, ",site"...)
	for e := 0; e < *extraTags; e++ {
		sc := 1000
		if e < len(extraTagScales) {
			sc = extraTagScales[e]
		}
		b = append(b, ",e"...)
		b = appendDigits(b, uint64(e), 2)
		b = append(b, '_')
		b = appendDigits(b, uint64(id/sc), 8)
	}
	return b
}

func appendDigits(b []byte, v uint64, w int) []byte {
	var t [20]byte
	for i := w - 1; i >= 0; i-- {
		t[i] = byte('0' + v%10)
		v /= 10
	}
	return append(b, t[:w]...)
}

func parseDigits(b []byte) (uint64, bool) {
	var v uint64
	for _, c := range b {
		if c < '0' || c > '9' {
			return 0, false
		}
		v = v*10 + uint64(c-'0')
	}
	return v, true
}

// ---------------------------------------------------------------- versions

type vset struct {
	u, g []atomic.Uint32
	c    [5]atomic.Uint32
	s    atomic.Uint32
}

func newVset(n int) *vset {
	return &vset{u: make([]atomic.Uint32, n), g: make([]atomic.Uint32, (n+9)/10)}
}

func (v *vset) of(id int) [4]uint32 {
	return [4]uint32{v.u[id].Load(), v.g[id/10].Load(), v.c[classOf(id)].Load(), v.s.Load()}
}

func (v *vset) slot(tag string) *atomic.Uint32 {
	switch {
	case tag == "site":
		return &v.s
	case len(tag) == 9 && tag[0] == 'u':
		if x, ok := parseDigits([]byte(tag[1:])); ok && int(x) < len(v.u) {
			return &v.u[x]
		}
	case len(tag) == 8 && tag[0] == 'g':
		if x, ok := parseDigits([]byte(tag[1:])); ok && int(x) < len(v.g) {
			return &v.g[x]
		}
	case len(tag) == 3 && tag[0] == 'c':
		for i, c := range covName {
			if c == tag {
				return &v.c[i]
			}
		}
	}
	return nil
}

func (v *vset) nonzero() map[string]uint32 {
	m := map[string]uint32{}
	for i := range v.u {
		if x := v.u[i].Load(); x != 0 {
			m["u"+string(appendDigits(nil, uint64(i), 8))] = x
		}
	}
	for i := range v.g {
		if x := v.g[i].Load(); x != 0 {
			m["g"+string(appendDigits(nil, uint64(i), 7))] = x
		}
	}
	for i := range v.c {
		if x := v.c[i].Load(); x != 0 {
			m[covName[i]] = x
		}
	}
	if x := v.s.Load(); x != 0 {
		m["site"] = x
	}
	return m
}

func poolOffset(id int, v [4]uint32) int {
	x := splitmix(uint64(id) ^ uint64(v[0])<<32)
	x = splitmix(x ^ uint64(v[1]) ^ uint64(v[2])<<21 ^ uint64(v[3])<<42)
	return int(x % poolSpan)
}

// The 64-byte line: "id=%08d u=%010d g=%010d c=%010d s=%010d\n".
func appendPrefix(b []byte, id int, v [4]uint32) []byte {
	b = append(b, "id="...)
	b = appendDigits(b, uint64(id), 8)
	for i, k := range []string{" u=", " g=", " c=", " s="} {
		b = append(b, k...)
		b = appendDigits(b, uint64(v[i]), 10)
	}
	return append(b, '\n')
}

// validate checks a body against the id it was requested for and returns
// the versions it carries.
func validate(id int, body []byte) ([4]uint32, bool) {
	var v [4]uint32
	if len(body) != bodySize || string(body[0:3]) != "id=" || body[63] != '\n' {
		return v, false
	}
	x, ok := parseDigits(body[3:11])
	if !ok || int(x) != id {
		return v, false
	}
	for i := 0; i < 4; i++ {
		y, ok := parseDigits(body[14+13*i : 24+13*i])
		if !ok {
			return v, false
		}
		v[i] = uint32(y)
	}
	off := poolOffset(id, v)
	return v, bytes.Equal(body[prefixLen:], pool[off:off+bodySize-prefixLen])
}

// ---------------------------------------------------------------- origin

func serve() {
	cur, acked := newVset(N), newVset(N)
	fetch := make([]atomic.Uint32, N)
	mark := make([]uint32, N)
	isHot := make([]bool, N)
	for _, id := range hot {
		isHot[id] = true
	}
	var total, forbidden atomic.Int64
	var forbid atomic.Bool
	var markMu sync.Mutex
	mux := http.NewServeMux()
	mux.HandleFunc("/stats", func(w http.ResponseWriter, r *http.Request) { fmt.Fprintf(w, "%d", total.Load()) })
	mux.HandleFunc("/mark", func(w http.ResponseWriter, r *http.Request) {
		markMu.Lock()
		for i := range fetch {
			mark[i] = fetch[i].Load()
		}
		markMu.Unlock()
	})
	mux.HandleFunc("/fetchstats", func(w http.ResponseWriter, r *http.Request) {
		markMu.Lock()
		defer markMu.Unlock()
		var distinct, multi, sDistinct, sMulti, sReq, hotReq int64
		var byClass [5]int64
		for i := range fetch {
			f := fetch[i].Load()
			d := f - mark[i]
			if f > 0 {
				distinct++
			}
			if f > 1 {
				multi++
			}
			if d > 0 {
				sDistinct++
				sReq += int64(d)
				byClass[classOf(i)] += int64(d)
				if isHot[i] {
					hotReq += int64(d)
				}
			}
			if d > 1 {
				sMulti++
			}
		}
		json.NewEncoder(w).Encode(map[string]any{"total": total.Load(), "forbidden": forbidden.Load(), "forbid": forbid.Load(),
			"distinct": distinct, "multi": multi,
			"since_mark": map[string]any{"requests": sReq, "distinct": sDistinct, "multi": sMulti, "hot": hotReq,
				"by_class": map[string]int64{"c00": byClass[0], "c05": byClass[1], "c10": byClass[2], "c25": byClass[3], "c50": byClass[4]}}})
	})
	mux.HandleFunc("/bump", func(w http.ResponseWriter, r *http.Request) {
		p := cur.slot(r.URL.Query().Get("tag"))
		if p == nil || r.Method != http.MethodPost {
			http.Error(w, "POST with a known tag", http.StatusBadRequest)
			return
		}
		fmt.Fprintf(w, "%d", p.Add(1))
	})
	mux.HandleFunc("/ack", func(w http.ResponseWriter, r *http.Request) {
		p := acked.slot(r.URL.Query().Get("tag"))
		v, err := strconv.ParseUint(r.URL.Query().Get("v"), 10, 32)
		if p == nil || err != nil || r.Method != http.MethodPost {
			http.Error(w, "POST with a known tag and v", http.StatusBadRequest)
			return
		}
		for {
			o := p.Load()
			if uint32(v) <= o || p.CompareAndSwap(o, uint32(v)) {
				break
			}
		}
	})
	mux.HandleFunc("/acked", func(w http.ResponseWriter, r *http.Request) { json.NewEncoder(w).Encode(acked.nonzero()) })
	mux.HandleFunc("/forbid", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			http.Error(w, "POST", http.StatusBadRequest)
			return
		}
		forbid.Store(r.URL.Query().Get("on") == "1")
	})
	cl, err := net.Listen("tcp", *control)
	if err != nil {
		panic(err)
	}
	go func() { panic(http.Serve(cl, mux)) }()
	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		panic(err)
	}
	for {
		c, err := ln.Accept()
		if err != nil {
			panic(err)
		}
		go func(c net.Conn) {
			defer c.Close()
			r := bufio.NewReaderSize(c, 8192)
			w := bufio.NewWriterSize(c, 64<<10)
			out := make([]byte, 0, 256)
			for {
				line, err := r.ReadSlice('\n')
				if err != nil {
					return
				}
				id := -1
				if i := bytes.Index(line, []byte(" /o/")); i >= 0 {
					rest := line[i+4:]
					if j := bytes.IndexByte(rest, ' '); j > 0 {
						if x, ok := parseDigits(rest[:j]); ok && int(x) < N {
							id = int(x)
						}
					}
				}
				for {
					h, err := r.ReadSlice('\n')
					if err != nil {
						return
					}
					if len(h) <= 2 {
						break
					}
				}
				out = out[:0]
				switch {
				case id < 0:
					out = append(out, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"...)
					w.Write(out)
				case forbid.Load():
					forbidden.Add(1)
					out = append(out, "HTTP/1.1 500 Origin Fetch Forbidden\r\nContent-Length: 0\r\n\r\n"...)
					w.Write(out)
				default:
					fetch[id].Add(1)
					total.Add(1)
					v := cur.of(id)
					out = append(out, "HTTP/1.1 200 OK\r\nContent-Length: "...)
					out = strconv.AppendInt(out, int64(bodySize), 10)
					out = append(out, "\r\nxkey: "...)
					out = appendTags(out, id)
					out = append(out, "\r\n\r\n"...)
					out = appendPrefix(out, id, v)
					w.Write(out)
					off := poolOffset(id, v)
					w.Write(pool[off : off+bodySize-prefixLen])
				}
				if r.Buffered() == 0 {
					if w.Flush() != nil {
						return
					}
				}
			}
		}(c)
	}
}

// ---------------------------------------------------------------- client

var (
	ctl   = &http.Client{Timeout: 30 * time.Second}
	acked *vset
)

func ctlURL(p string) string { return "http://" + *control + p }

func ctlPost(p string) string {
	resp, err := ctl.Post(ctlURL(p), "text/plain", nil)
	if err != nil {
		panic(err)
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(resp.Body)
	if resp.StatusCode != 200 {
		panic("origin control " + p + ": " + string(b))
	}
	return strings.TrimSpace(string(b))
}

func loadAcked() {
	resp, err := ctl.Get(ctlURL("/acked"))
	if err != nil {
		panic(err)
	}
	defer resp.Body.Close()
	m := map[string]uint32{}
	if err := json.NewDecoder(resp.Body).Decode(&m); err != nil {
		panic(err)
	}
	for k, v := range m {
		if p := acked.slot(k); p != nil {
			p.Store(v)
		}
	}
}

type hconn struct {
	c    net.Conn
	r    *bufio.Reader
	get  []byte
	body []byte
}

const getTemplate = "GET /o/00000000 HTTP/1.1\r\nHost: bench\r\n\r\n"

func newConn() *hconn {
	return &hconn{get: []byte(getTemplate), body: make([]byte, 0, bodySize+4096)}
}

type reply struct {
	bodyBytes int64
	status    int
	body      []byte
	xkey      bool
	purged    int
	first     int64
	firstBody int64
}

var errProto = errors.New("protocol error")

// do sends one request and reads the whole response. Any error closes the
// connection; the next request dials again.
func (h *hconn) do(req []byte, timeout time.Duration) (rp reply, err error) {
	// The cache closes a keep-alive connection that stays idle past its
	// timeout_idle; a request that finds its reused connection closed
	// before any response byte arrives is sent once more on a new one.
	if h.c != nil {
		rp, err = h.once(req, timeout)
		if err == nil || !errors.Is(err, errReused) {
			return rp, err
		}
		C.reconnects.Add(1)
	}
	return h.once(req, timeout)
}

var errReused = errors.New("reused connection closed before the response")

// bodyArrived returns the time at which the first body byte is in hand: now
// when it came with the headers, otherwise when the next segment arrives. The
// status line says only that the cache has started to answer; a cache that
// reads the body from disk after sending the headers shows here.
func (h *hconn) bodyArrived() (int64, error) {
	if h.r.Buffered() == 0 {
		if _, err := h.r.Peek(1); err != nil {
			return 0, err
		}
	}
	return time.Now().UnixNano(), nil
}

func (h *hconn) once(req []byte, timeout time.Duration) (rp reply, err error) {
	reused := h.c != nil
	if h.c == nil {
		c, err := net.DialTimeout("tcp", *target, 10*time.Second)
		if err != nil {
			return rp, err
		}
		c.(*net.TCPConn).SetNoDelay(true)
		h.c, h.r = c, bufio.NewReaderSize(c, 32<<10)
	}
	defer func() {
		if err != nil && h.c != nil {
			h.c.Close()
			h.c = nil
		}
	}()
	h.c.SetDeadline(time.Now().Add(timeout))
	if _, err = h.c.Write(req); err != nil {
		if reused {
			err = fmt.Errorf("%w: %v", errReused, err)
		}
		return rp, err
	}
	line, err := h.r.ReadSlice('\n')
	if err != nil {
		if reused && len(line) == 0 && (errors.Is(err, io.EOF) || errors.Is(err, syscall.ECONNRESET)) {
			err = fmt.Errorf("%w: %v", errReused, err)
		}
		return rp, err
	}
	// ReadSlice returns what the first segment brought, without waiting for
	// the rest of the response.
	rp.first = time.Now().UnixNano()
	if len(line) < 12 || !bytes.HasPrefix(line, []byte("HTTP/1.")) {
		return rp, errProto
	}
	st, ok := parseDigits(line[9:12])
	if !ok {
		return rp, errProto
	}
	rp.status = int(st)
	cl, chunked, closeAfter := -1, false, false
	rp.purged = -1
	for {
		l, err := h.r.ReadSlice('\n')
		if err != nil {
			return rp, err
		}
		if len(l) <= 2 {
			break
		}
		c := bytes.IndexByte(l, ':')
		if c < 0 {
			return rp, errProto
		}
		name, val := l[:c], bytes.TrimSpace(l[c+1:])
		switch {
		case bytes.EqualFold(name, []byte("content-length")):
			x, ok := parseDigits(val)
			if !ok {
				return rp, errProto
			}
			cl = int(x)
		case bytes.EqualFold(name, []byte("transfer-encoding")):
			chunked = bytes.EqualFold(val, []byte("chunked"))
		case bytes.EqualFold(name, []byte("connection")):
			closeAfter = bytes.EqualFold(val, []byte("close"))
		case bytes.EqualFold(name, []byte("xkey")):
			rp.xkey = true
		case bytes.EqualFold(name, []byte("x-purged")):
			if x, ok := parseDigits(val); ok {
				rp.purged = int(x)
			}
		}
	}
	b := h.body[:0]
	switch {
	case chunked:
		for {
			l, err := h.r.ReadSlice('\n')
			if err != nil {
				return rp, err
			}
			l = bytes.TrimSpace(l)
			if i := bytes.IndexByte(l, ';'); i >= 0 {
				l = l[:i]
			}
			n, err := strconv.ParseUint(string(l), 16, 32)
			if err != nil {
				return rp, errProto
			}
			if n == 0 {
				for {
					t, err := h.r.ReadSlice('\n')
					if err != nil {
						return rp, err
					}
					if len(t) <= 2 {
						break
					}
				}
				break
			}
			if len(b)+int(n) > cap(b) {
				nb := make([]byte, len(b), len(b)+int(n)+4096)
				copy(nb, b)
				b = nb
			}
			b = b[:len(b)+int(n)]
			if rp.firstBody == 0 {
				if rp.firstBody, err = h.bodyArrived(); err != nil {
					return rp, err
				}
			}
			read, readErr := io.ReadFull(h.r, b[len(b)-int(n):])
			rp.bodyBytes += int64(read)
			if readErr != nil {
				return rp, readErr
			}
			if _, err = h.r.Discard(2); err != nil {
				return rp, err
			}
		}
	case cl >= 0:
		if cl > cap(b) {
			b = make([]byte, 0, cl)
		}
		b = b[:cl]
		if cl > 0 {
			if rp.firstBody, err = h.bodyArrived(); err != nil {
				return rp, err
			}
		}
		read, readErr := io.ReadFull(h.r, b)
		rp.bodyBytes += int64(read)
		if readErr != nil {
			return rp, readErr
		}
	default:
		return rp, errProto
	}
	h.body = b[:0]
	rp.body = b
	if closeAfter {
		h.c.Close()
		h.c = nil
	}
	return rp, nil
}

// ---------------------------------------------------------------- records

const (
	kRead = iota
	kGroupPurge
	kRefill
	kCovPurge
	kClosed
	kFill
	kProbe
)

const (
	fOK = 1 << iota
	fStale
	fLate
	fMissed
	fMeasured
	fXkeyLeak
	fBadBody
	fPurgeCount
)

// Bits of rec.flags2; flags has no bit left.
const (
	// Sent by a read worker added while every other worker was busy.
	f2Grown = 1 << iota
)

// 40 bytes on disk: sched, sent, done (unix ns), id, status, kind, flags,
// retries, flags2, observed version sum. A missed slot has sent = done = 0.
// first and firstBody, when the status line and the first body byte had
// arrived, stay out of the file.
type rec struct {
	sched, sent, done int64
	first, firstBody  int64
	id                int32
	status            int16
	kind, flags       uint8
	retries, flags2   uint16
	obs               uint32
}

type counters struct {
	bodyBytes                                                                                     atomic.Int64
	ok, errs, stale, leak, badBody, missed, late, purgeFail, purgeRetries, purgeCount, reconnects atomic.Int64
}

var C counters

// Failed fetches of a fill run with -fill-count-failed.
var failedFetch struct {
	total, transport, truncated, status atomic.Int64
	mu                                  sync.Mutex
	codes                               map[int]int64
}

func failedStatus(code int) {
	failedFetch.total.Add(1)
	failedFetch.status.Add(1)
	failedFetch.mu.Lock()
	if failedFetch.codes == nil {
		failedFetch.codes = map[int]int64{}
	}
	failedFetch.codes[code]++
	failedFetch.mu.Unlock()
}

// cutOff reports an error that ended a response after its status line: the
// cache gave up on the body, which is how a fetch that fails while it is
// being streamed to the client looks. A timeout is a stuck cache, not a
// failed fetch, and stays a transport error.
func cutOff(rp reply, err error) bool {
	return rp.status != 0 && (errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) || errors.Is(err, syscall.ECONNRESET))
}

func note(what string, n int64, format string, a ...any) {
	if n <= 10 {
		fmt.Fprintf(os.Stderr, what+": "+format+"\n", a...)
	}
}

// get reads one id and validates it.
func (h *hconn) getID(id int, r *rec) {
	need := acked.of(id)
	d := h.get[7:15]
	v := id
	for i := 7; i >= 0; i-- {
		d[i] = byte('0' + v%10)
		v /= 10
	}
	r.id = int32(id)
	r.sent = time.Now().UnixNano()
	rp, err := h.do(h.get, *reqTimeout)
	r.done, r.first, r.firstBody = time.Now().UnixNano(), rp.first, rp.firstBody
	if *action == "fill" {
		C.bodyBytes.Add(rp.bodyBytes)
	}
	r.status = int16(rp.status)
	// Only a fill expects fetches to fail; every other action treats them as
	// errors. The connection needs no care here: do() closes it on an error
	// and dials again for the next request.
	count := *fillCountFailed && *action == "fill"
	if err != nil {
		if count {
			failedFetch.total.Add(1)
			if cutOff(rp, err) {
				failedFetch.truncated.Add(1)
			} else {
				failedFetch.transport.Add(1)
			}
			note("failed fetch", failedFetch.total.Load(), "id=%d status=%d err=%v", id, rp.status, err)
			return
		}
		note("request error", C.errs.Add(1), "id=%d err=%v", id, err)
		return
	}
	if rp.xkey && !*allowXkey {
		r.flags |= fXkeyLeak
		note("xkey header delivered", C.leak.Add(1), "id=%d", id)
	}
	if rp.status != 200 {
		if count {
			failedStatus(rp.status)
			note("failed fetch", failedFetch.total.Load(), "id=%d status=%d", id, rp.status)
			return
		}
		note("bad status", C.errs.Add(1), "id=%d status=%d", id, rp.status)
		return
	}
	// A chunked body that ended cleanly but short is a cut-off response too;
	// a body of the right length with wrong content stays a hard error.
	if count && len(rp.body) < bodySize {
		failedFetch.total.Add(1)
		failedFetch.truncated.Add(1)
		note("failed fetch", failedFetch.total.Load(), "id=%d short body len=%d", id, len(rp.body))
		return
	}
	got, ok := validate(id, rp.body)
	if !ok {
		r.flags |= fBadBody
		note("bad body", C.badBody.Add(1), "id=%d len=%d", id, len(rp.body))
		C.errs.Add(1)
		return
	}
	r.obs = got[0] + got[1] + got[2] + got[3]
	for i := range got {
		if got[i] < need[i] {
			r.flags |= fStale
			note("stale delivery", C.stale.Add(1), "id=%d tag=%d got=%d required=%d", id, i, got[i], need[i])
			return
		}
	}
	if r.flags&fXkeyLeak == 0 {
		r.flags |= fOK
		C.ok.Add(1)
	}
}

// probeID reads one id with origin fetches forbidden: 200 must validate and be
// fresh (hit), 503 counts as a miss without incrementing errors, and any other
// status, stale body, bad body, xkey leak or transport error fails hard.
func (h *hconn) probeID(id int, r *rec) (hit bool, miss bool) {
	need := acked.of(id)
	d := h.get[7:15]
	v := id
	for i := 7; i >= 0; i-- {
		d[i] = byte('0' + v%10)
		v /= 10
	}
	r.id = int32(id)
	r.sent = time.Now().UnixNano()
	rp, err := h.do(h.get, *reqTimeout)
	r.done = time.Now().UnixNano()
	r.status = int16(rp.status)
	if err != nil {
		note("probe error", C.errs.Add(1), "id=%d err=%v", id, err)
		return false, false
	}
	if rp.xkey && !*allowXkey {
		r.flags |= fXkeyLeak
		note("xkey header delivered", C.leak.Add(1), "id=%d", id)
	}
	if rp.status == 503 {
		if r.flags&fXkeyLeak != 0 {
			return false, false
		}
		return false, true
	}
	if rp.status != 200 {
		note("probe bad status", C.errs.Add(1), "id=%d status=%d", id, rp.status)
		return false, false
	}
	got, ok := validate(id, rp.body)
	if !ok {
		r.flags |= fBadBody
		note("bad body", C.badBody.Add(1), "id=%d len=%d", id, len(rp.body))
		C.errs.Add(1)
		return false, false
	}
	r.obs = got[0] + got[1] + got[2] + got[3]
	for i := range got {
		if got[i] < need[i] {
			r.flags |= fStale
			note("stale delivery", C.stale.Add(1), "id=%d tag=%d got=%d required=%d", id, i, got[i], need[i])
			return false, false
		}
	}
	if r.flags&fXkeyLeak == 0 {
		r.flags |= fOK
		C.ok.Add(1)
		return true, false
	}
	return false, false
}

// purgeUnversioned sends a purge for a synthetic tag that no object carries,
// skipping origin /bump and /ack while still retrying HTTP 503 up to -purge-timeout.
func (h *hconn) purgeUnversioned(tag string, r *rec) {
	req := []byte("PURGE / HTTP/1.1\r\nHost: bench\r\nX-Purge-Tag: " + tag + "\r\n\r\n")
	r.sent = time.Now().UnixNano()
	deadline := time.Now().Add(*purgeTimeout)
	var rp reply
	var err error
	for {
		rp, err = h.do(req, time.Until(deadline))
		if err != nil || rp.status != 503 || time.Now().Add(100*time.Millisecond).After(deadline) {
			break
		}
		r.retries++
		C.purgeRetries.Add(1)
		time.Sleep(100 * time.Millisecond)
	}
	r.done = time.Now().UnixNano()
	r.status = int16(rp.status)
	r.obs = uint32(max(rp.purged, 0))
	if err != nil || rp.status != 200 {
		note("synthetic purge failed", C.purgeFail.Add(1), "tag=%s status=%d err=%v", tag, rp.status, err)
		return
	}
	if *expectPurged && rp.purged != 0 {
		r.flags |= fPurgeCount
		note("synthetic purge count", C.purgeCount.Add(1), "tag=%s purged=%d expected=0", tag, rp.purged)
		C.purgeFail.Add(1)
		return
	}
	r.flags |= fOK
	C.ok.Add(1)
}

// purge advances the tag's version at the origin, sends the purge and
// records the acknowledgement. A 503 is retried every 100 ms until
// -purge-timeout; the record's times start at the first attempt.
func (h *hconn) purge(tag string, expect int, r *rec) {
	h.purgeVersion(tag, bump(tag), expect, r)
}

// bump advances the tag's version at the origin, as every purge must
// before it is sent, and returns the new version.
func bump(tag string) uint64 {
	v, _ := strconv.ParseUint(ctlPost("/bump?tag="+tag), 10, 32)
	return v
}

// A URL group keeps one acknowledgement so its refill checks use the same
// version boundary as a tag purge, after all ten native purges succeed.
func (h *hconn) purgeVersion(tag string, v uint64, expect int, r *rec) {
	requests := [][]byte{[]byte("PURGE / HTTP/1.1\r\nHost: bench\r\nX-Purge-Tag: " + tag + "\r\n\r\n")}
	if *urlPurge {
		if !strings.HasPrefix(tag, "g") {
			panic("URL purge requires a group tag")
		}
		group, err := strconv.Atoi(tag[1:])
		if err != nil {
			panic(err)
		}
		requests = nil
		for id := group * 10; id < group*10+10; id++ {
			requests = append(requests, []byte(fmt.Sprintf("PURGE /o/%08d HTTP/1.1\r\nHost: bench\r\nX-Purge-URL: 1\r\n\r\n", id)))
		}
	}
	r.sent = time.Now().UnixNano()
	deadline := time.Now().Add(*purgeTimeout)
	var rp reply
	var err error
	if *fault == "skip-purge" {
		rp.status = 200
	} else {
		for _, req := range requests {
			for {
				rp, err = h.do(req, time.Until(deadline))
				if err != nil || rp.status != 503 || time.Now().Add(100*time.Millisecond).After(deadline) {
					break
				}
				r.retries++
				C.purgeRetries.Add(1)
				time.Sleep(100 * time.Millisecond)
			}
			if err != nil || rp.status != 200 {
				break
			}
		}
	}
	r.done = time.Now().UnixNano()
	r.status = int16(rp.status)
	r.obs = uint32(max(rp.purged, 0))
	if err != nil || rp.status != 200 {
		note("purge failed", C.purgeFail.Add(1), "tag=%s status=%d err=%v", tag, rp.status, err)
		return
	}
	if *expectPurged && *fault == "" && rp.purged != expect {
		r.flags |= fPurgeCount
		note("purge count", C.purgeCount.Add(1), "tag=%s purged=%d expected=%d", tag, rp.purged, expect)
		C.purgeFail.Add(1)
		return
	}
	p := acked.slot(tag)
	for {
		o := p.Load()
		if uint32(v) <= o || p.CompareAndSwap(o, uint32(v)) {
			break
		}
	}
	ctlPost(fmt.Sprintf("/ack?tag=%s&v=%d", tag, v))
	r.flags |= fOK
}

// ---------------------------------------------------------------- key sets

func idsOf(spec string) []int32 {
	p := strings.Split(spec, ":")
	r := rand.New(rand.NewSource(streamSeed(*label + "/" + spec)))
	shuffle := func(a []int32) []int32 {
		r.Shuffle(len(a), func(i, j int) { a[i], a[j] = a[j], a[i] })
		return a
	}
	rng := func(a, b int) []int32 {
		out := make([]int32, 0, b-a)
		for i := a; i < b; i++ {
			out = append(out, int32(i))
		}
		return out
	}
	atoi := func(s string) int {
		x, err := strconv.Atoi(s)
		if err != nil {
			panic("bad set " + spec)
		}
		return x
	}
	switch p[0] {
	case "all":
		return rng(0, N)
	case "all-shuffled":
		return shuffle(rng(0, N))
	case "hot":
		return append([]int32(nil), hot...)
	case "range":
		return rng(atoi(p[1]), atoi(p[2]))
	case "sample":
		a := shuffle(rng(atoi(p[1]), atoi(p[2])))
		return a[:min(atoi(p[3]), len(a))]
	case "class", "notclass":
		c := uint8(parseClass(p[1]))
		a := []int32{}
		for id := 0; id < N; id++ {
			if (classOf(id) == c) == (p[0] == "class") {
				a = append(a, int32(id))
			}
		}
		a = shuffle(a)
		if len(p) > 2 {
			a = a[:min(atoi(p[2]), len(a))]
		}
		return a
	case "class-range", "notclass-range":
		c := uint8(parseClass(p[1]))
		lo, hi := max(atoi(p[2]), 0), min(atoi(p[3]), N)
		a := []int32{}
		for id := lo; id < hi; id++ {
			if (classOf(id) == c) == (p[0] == "class-range") {
				a = append(a, int32(id))
			}
		}
		a = shuffle(a)
		if len(p) > 4 {
			a = a[:min(atoi(p[4]), len(a))]
		}
		return a
	case "cohort-groups":
		// Deterministic label-independent cohort of G whole groups of class cXX,
		// so warm-up, paced, and closed phases share the exact same key set.
		c := uint8(parseClass(p[1]))
		gWant := atoi(p[2])
		groups := []int{}
		for g := 0; g < len(groupCov); g++ {
			if groupCov[g] == c && g*10+9 < N {
				groups = append(groups, g)
			}
		}
		cr := rand.New(rand.NewSource(streamSeed("cohort/" + spec)))
		cr.Shuffle(len(groups), func(i, j int) { groups[i], groups[j] = groups[j], groups[i] })
		if gWant < len(groups) {
			groups = groups[:gWant]
		}
		a := make([]int32, 0, len(groups)*10)
		for _, g := range groups {
			for id := g * 10; id < g*10+10; id++ {
				a = append(a, int32(id))
			}
		}
		return a
	case "groups":
		// The keys of the groups a paced run's -mix-offset range purged.
		order := groupOrder()
		a := []int32{}
		for _, g := range order[atoi(p[1]) : atoi(p[1])+atoi(p[2])] {
			for id := g * 10; id < g*10+10; id++ {
				a = append(a, int32(id))
			}
		}
		return a
	}
	panic("bad set " + spec)
}

// groupOrder is the run's seeded order of the groups outside c00 that a
// replacement mix purges, so successive phases take disjoint ranges of it.
func groupOrder() []int {
	order := []int{}
	for g := 0; g < len(groupCov); g++ {
		if groupCov[g] != 0 && g*10+9 < N {
			order = append(order, g)
		}
	}
	rand.New(rand.NewSource(streamSeed("group-order"))).Shuffle(len(order), func(i, j int) { order[i], order[j] = order[j], order[i] })
	return order
}

// carriers lists the ids carrying a tag, bounded by -carriers-limit when set.
func carriers(tag string) []int32 {
	lim := N
	if *carriersLimit > 0 && *carriersLimit < lim {
		lim = *carriersLimit
	}
	a := []int32{}
	switch {
	case tag == "site":
		a = make([]int32, lim)
		for i := 0; i < lim; i++ {
			a[i] = int32(i)
		}
		return a
	case tag[0] == 'u':
		x, _ := parseDigits([]byte(tag[1:]))
		if int(x) < lim {
			return append(a, int32(x))
		}
		return a
	case tag[0] == 'g':
		x, _ := parseDigits([]byte(tag[1:]))
		for id := int(x) * 10; id < int(x)*10+10 && id < lim; id++ {
			a = append(a, int32(id))
		}
		return a
	}
	c := uint8(parseClass(tag))
	for id := 0; id < lim; id++ {
		if classOf(id) == c {
			a = append(a, int32(id))
		}
	}
	return a
}

func hashIDs(a []int32) string {
	h := sha256.New()
	var b [4]byte
	for _, x := range a {
		binary.LittleEndian.PutUint32(b[:], uint32(x))
		h.Write(b[:])
	}
	return fmt.Sprintf("%x", h.Sum(nil))
}

func countClass(c int) int {
	n := 0
	for id := 0; id < N; id++ {
		if int(classOf(id)) == c {
			n++
		}
	}
	return n
}

// ---------------------------------------------------------------- output

func percentiles(v []int64) map[string]any {
	out := map[string]any{"n": len(v)}
	if len(v) == 0 {
		return out
	}
	sort.Slice(v, func(a, b int) bool { return v[a] < v[b] })
	for _, q := range []struct {
		n string
		p float64
	}{{"p50", .5}, {"p90", .9}, {"p95", .95}, {"p99", .99}, {"p999", .999}} {
		i := max(int(math.Ceil(q.p*float64(len(v))))-1, 0)
		out[q.n+"_ms"] = float64(v[i]) / 1e6
	}
	out["max_ms"] = float64(v[len(v)-1]) / 1e6
	return out
}

func writeRecords(recs [][]rec) {
	if *outPath == "" {
		return
	}
	f, err := os.Create(*outPath)
	if err != nil {
		panic(err)
	}
	w := bufio.NewWriterSize(f, 1<<20)
	var b [40]byte
	for _, rs := range recs {
		for _, r := range rs {
			binary.LittleEndian.PutUint64(b[0:], uint64(r.sched))
			binary.LittleEndian.PutUint64(b[8:], uint64(r.sent))
			binary.LittleEndian.PutUint64(b[16:], uint64(r.done))
			binary.LittleEndian.PutUint32(b[24:], uint32(r.id))
			binary.LittleEndian.PutUint16(b[28:], uint16(r.status))
			b[30], b[31] = r.kind, r.flags
			binary.LittleEndian.PutUint16(b[32:], r.retries)
			binary.LittleEndian.PutUint16(b[34:], r.flags2)
			binary.LittleEndian.PutUint32(b[36:], r.obs)
			w.Write(b[:])
		}
	}
	if err := w.Flush(); err != nil {
		panic(err)
	}
	f.Close()
}

func epoch(t float64) time.Time {
	s := math.Floor(t)
	return time.Unix(int64(s), int64((t-s)*1e9))
}

func rusage() float64 {
	var u syscall.Rusage
	syscall.Getrusage(syscall.RUSAGE_SELF, &u)
	return float64(u.Utime.Sec+u.Stime.Sec) + float64(u.Utime.Usec+u.Stime.Usec)/1e6
}

func memAvailable() int64 {
	b, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return -1
	}
	for _, l := range strings.Split(string(b), "\n") {
		if strings.HasPrefix(l, "MemAvailable:") {
			f := strings.Fields(l)
			x, _ := strconv.ParseInt(f[1], 10, 64)
			return x * 1024
		}
	}
	return -1
}

func diskFree(p string) int64 {
	var s syscall.Statfs_t
	if syscall.Statfs(p, &s) != nil {
		return -1
	}
	return int64(s.Bavail) * int64(s.Bsize)
}

// ---------------------------------------------------------------- actions

func runFill(sum map[string]any) [][]rec {
	from, to := *fillFrom, min(*fillTo, N)
	var next atomic.Int64
	next.Store(int64(from))
	var stop atomic.Bool
	var reason atomic.Value
	reason.Store("")
	began := time.Now()
	perSec := make([]atomic.Int64, 36000)
	if *guardMemGiB > 0 || *guardDiskGiB > 0 {
		go func() {
			for !stop.Load() {
				m, d := memAvailable(), diskFree(*guardPath)
				if *guardMemGiB > 0 && m >= 0 && float64(m) < *guardMemGiB*(1<<30) {
					reason.Store(fmt.Sprintf("MemAvailable %d below %.1f GiB", m, *guardMemGiB))
					stop.Store(true)
				}
				if *guardDiskGiB > 0 && d >= 0 && float64(d) < *guardDiskGiB*(1<<30) {
					reason.Store(fmt.Sprintf("free disk %d below %.1f GiB", d, *guardDiskGiB))
					stop.Store(true)
				}
				time.Sleep(200 * time.Millisecond)
			}
		}()
	}
	recs := make([][]rec, *workers)
	lat := make([][]int64, *workers)
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			for !stop.Load() {
				id := int(next.Add(1) - 1)
				if id >= to {
					return
				}
				if *fillRate > 0 {
					// Each fill has its own start time, so the rate does
					// not depend on the number of workers. A store that
					// answers slower than the rate holds the fill back.
					time.Sleep(time.Until(began.Add(time.Duration(float64(id-from) / *fillRate * float64(time.Second)))))
				}
				r := rec{kind: kFill}
				h.getID(id, &r)
				r.sched = r.sent
				recs[w] = append(recs[w], r)
				if r.flags&fOK != 0 {
					lat[w] = append(lat[w], r.done-r.sent)
				}
				if s := int(time.Duration(r.done - began.UnixNano()).Seconds()); s >= 0 && s < len(perSec) {
					perSec[s].Add(1)
				}
			}
		}(w)
	}
	wg.Wait()
	stop.Store(true)
	done := min(int(next.Load()), to)
	all := []int64{}
	for _, l := range lat {
		all = append(all, l...)
	}
	secs := []int64{}
	for i := range perSec {
		secs = append(secs, perSec[i].Load())
	}
	for len(secs) > 0 && secs[len(secs)-1] == 0 {
		secs = secs[:len(secs)-1]
	}
	sum["from"], sum["to_requested"], sum["filled_to"] = from, to, done
	sum["issued"] = done - from
	sum["guard_stopped"] = done < to
	sum["guard_reason"] = reason.Load()
	sum["latency"] = percentiles(all)
	sum["completions_per_second"] = secs
	sum["mem_available_end"], sum["disk_free_end"] = memAvailable(), diskFree(*guardPath)
	return recs
}

func runRead(sum map[string]any) [][]rec {
	ids := idsOf(*set)
	sum["set"], sum["ids"], sum["ids_sha256"] = *set, len(ids), hashIDs(ids)
	var next atomic.Int64
	okMap := make([]atomic.Bool, N)
	recs := make([][]rec, *workers)
	lat := make([][]int64, *workers)
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			for {
				i := int(next.Add(1) - 1)
				if i >= len(ids) {
					return
				}
				r := rec{kind: kProbe}
				h.getID(int(ids[i]), &r)
				r.sched = r.sent
				recs[w] = append(recs[w], r)
				if r.flags&fOK != 0 {
					okMap[ids[i]].Store(true)
					lat[w] = append(lat[w], r.done-r.sent)
				}
			}
		}(w)
	}
	wg.Wait()
	all := []int64{}
	for _, l := range lat {
		all = append(all, l...)
	}
	sum["latency"] = percentiles(all)
	covered := 0
	bm := make([]byte, (N+7)/8)
	for i := range okMap {
		if okMap[i].Load() {
			covered++
			bm[i/8] |= 1 << (i % 8)
		}
	}
	sum["covered"] = covered
	if *bitmapPath != "" {
		if err := os.WriteFile(*bitmapPath, bm, 0o644); err != nil {
			panic(err)
		}
		sum["bitmap_sha256"] = fmt.Sprintf("%x", sha256.Sum256(bm))
	}
	return recs
}

type slot struct {
	sched int64
	id    int32
}

type sideJob struct {
	at      time.Time
	kind    uint8
	group   int
	class   int
	ids     []int32
	version uint64
}

func runPaced(sum map[string]any) [][]rec {
	start, measure, end := epoch(*startAt), epoch(*measureFrom), epoch(*endAt)
	interval := float64(time.Second) / *rate
	nslots := int(math.Floor(end.Sub(start).Seconds() * *rate))
	r := rand.New(rand.NewSource(streamSeed(*label + "/reads")))
	var cohort []int32
	if strings.HasPrefix(*set, "cohort-groups:") {
		cohort = idsOf(*set)
		sum["cohort_size"], sum["cohort_sha256"] = len(cohort), hashIDs(cohort)
	}
	stream := make([]int32, nslots)
	for k := range stream {
		switch {
		case *set == "hot":
			stream[k] = hot[r.Intn(len(hot))]
		case cohort != nil:
			stream[k] = cohort[r.Intn(len(cohort))]
		default:
			stream[k] = int32(r.Intn(N))
		}
	}
	sum["slots"], sum["stream_sha256"], sum["set"] = nslots, hashIDs(stream), *set

	// Side jobs: group purges at -mix-rate from the run's seeded order of
	// groups outside c00, and at most one coverage purge.
	jobs := []sideJob{}
	if *mixRate > 0 {
		order := groupOrder()
		groups := []int32{}
		for k := 0; ; k++ {
			at := start.Add(time.Duration(float64(k) * float64(time.Second) / *mixRate))
			if !at.Before(end) {
				break
			}
			g := order[*mixOffset+k]
			jobs = append(jobs, sideJob{at: at, kind: kGroupPurge, group: g})
			groups = append(groups, int32(g))
		}
		sum["mix_groups"], sum["mix_groups_sha256"], sum["mix_offset_next"] = len(groups), hashIDs(groups), *mixOffset+len(groups)
	}
	if *covPurge != "" {
		// The key list (shuffled refill order) and the origin's version
		// are prepared now, so the purge leaves at its scheduled time and
		// the time it was sent is time zero of the purge timeline.
		c := parseClass(*covPurge)
		var covIDs []int32
		if *carriersLimit > 0 {
			covIDs = carriers(covName[c])
		} else {
			covIDs = idsOf("class:" + covName[c])
		}
		jobs = append(jobs, sideJob{at: epoch(*covPurgeAt), kind: kCovPurge, class: c,
			ids: covIDs, version: bump(covName[c])})
	}

	nw := *workers
	nside := *sideWorkers + *refillWorkers
	recs := make([][]rec, nside)
	// Idle read workers form a stack: the pacer hands each slot to the
	// worker that went idle last, so at low rates a few connections carry
	// all requests and stay within the cache's timeout_linger. Handing
	// slots round-robin over every connection leaves each one idle past
	// timeout_linger at low rates, so every request goes through the
	// waiter (MAIN.sess_herd rises by one per request).
	//
	// When every worker is waiting on a response, as in a store stall, the
	// pacer starts another worker with its own keep-alive connection for
	// the slot, so no slot waits; the pool never shrinks. Two other ways
	// fail. A large fixed pool raises cache CPU per request at high rates.
	// Sending such slots on one-request connections feeds back on itself
	// at high rates: connection set-up starves the driver's CPUs, more
	// workers look busy, and most slots are missed.
	type poolWorker struct{ ch chan slot }
	var idleMu, recsMu sync.Mutex
	var idle []*poolWorker
	var pool []*poolWorker
	var readRecs [][]rec
	var wg sync.WaitGroup
	late, miss := int64(*lateMs*1e6), int64(*missMs*1e6)
	mns := measure.UnixNano()
	startWorker := func(grown bool) *poolWorker {
		pw := &poolWorker{ch: make(chan slot, 1)}
		pool = append(pool, pw)
		wg.Add(1)
		go func() {
			defer wg.Done()
			h := newConn()
			var mine []rec
			for s := range pw.ch {
				x := rec{kind: kRead, sched: s.sched, id: s.id}
				if grown {
					x.flags2 |= f2Grown
				}
				if s.sched >= mns {
					x.flags |= fMeasured
				}
				if time.Now().UnixNano()-s.sched > miss {
					x.flags |= fMissed
					C.missed.Add(1)
				} else {
					h.getID(int(s.id), &x)
					if x.sent-s.sched > late {
						x.flags |= fLate
						C.late.Add(1)
					}
				}
				mine = append(mine, x)
				idleMu.Lock()
				idle = append(idle, pw)
				idleMu.Unlock()
			}
			recsMu.Lock()
			readRecs = append(readRecs, mine)
			recsMu.Unlock()
		}()
		return pw
	}
	for w := 0; w < nw; w++ {
		idle = append(idle, startWorker(false))
	}
	takeIdle := func() *poolWorker {
		idleMu.Lock()
		defer idleMu.Unlock()
		if len(idle) == 0 {
			return nil
		}
		pw := idle[len(idle)-1]
		idle = idle[:len(idle)-1]
		return pw
	}

	refills := make(chan slot, N+16)
	var refillWG, sideWG sync.WaitGroup
	for w := 0; w < *refillWorkers; w++ {
		go func(w int) {
			h := newConn()
			for s := range refills {
				x := rec{kind: kRefill, sched: s.sched}
				h.getID(int(s.id), &x)
				recs[*sideWorkers+w] = append(recs[*sideWorkers+w], x)
				refillWG.Done()
			}
		}(w)
	}
	side := make(chan sideJob, len(jobs)+1)
	for w := 0; w < *sideWorkers; w++ {
		sideWG.Add(1)
		go func(w int) {
			defer sideWG.Done()
			h := newConn()
			for j := range side {
				switch j.kind {
				case kGroupPurge:
					tag := "g" + string(appendDigits(nil, uint64(j.group), 7))
					x := rec{kind: kGroupPurge, sched: j.at.UnixNano(), id: int32(j.group)}
					h.purge(tag, 10, &x)
					recs[w] = append(recs[w], x)
					if x.flags&fOK != 0 {
						for id := j.group * 10; id < j.group*10+10; id++ {
							y := rec{kind: kRefill, sched: x.done}
							h.getID(id, &y)
							recs[w] = append(recs[w], y)
						}
					}
				case kCovPurge:
					ids := j.ids
					x := rec{kind: kCovPurge, sched: j.at.UnixNano(), id: int32(j.class)}
					h.purgeVersion(covName[j.class], j.version, len(ids), &x)
					recs[w] = append(recs[w], x)
					sum["cov_purge"] = map[string]any{"tag": covName[j.class], "keys": len(ids), "keys_sha256": hashIDs(ids),
						"sched_ns": x.sched, "sent_ns": x.sent, "ack_ns": x.done, "status": x.status, "retries": x.retries,
						"purged": x.obs, "ok": x.flags&fOK != 0}
					if x.flags&fOK != 0 && !*noRefill {
						refillWG.Add(len(ids))
						for _, id := range ids {
							refills <- slot{sched: x.done, id: id}
						}
					}
				}
			}
		}(w)
	}
	go func() {
		for _, j := range jobs {
			time.Sleep(time.Until(j.at))
			side <- j
		}
		close(side)
	}()

	var stopNow atomic.Bool
	if *stopFile != "" {
		go func() {
			for !stopNow.Load() {
				if _, err := os.Stat(*stopFile); err == nil {
					stopNow.Store(true)
					return
				}
				time.Sleep(50 * time.Millisecond)
			}
		}()
	}

	// The pacer never sends a slot early. If the pacer itself falls behind,
	// it hands out the overdue slots as fast as it can, so they leave close
	// together; each is flagged late, and a phase with more than 1% late
	// slots is invalid. A slot more than -miss-ms behind when its worker
	// gets it is counted as missed instead of sent.
	time.Sleep(time.Until(start))
	s0 := start.UnixNano()
	var grown, waited int64
	actualEnd := end
	for k := 0; k < nslots; k++ {
		if stopNow.Load() {
			actualEnd = time.Now()
			break
		}
		t := s0 + int64(float64(k)*interval)
		// Go's timers wake up to about a millisecond late, which would show
		// as lateness on every slot; the last stretch before a slot yields
		// instead of sleeping.
		for {
			d := t - time.Now().UnixNano()
			if d <= 0 || stopNow.Load() {
				break
			}
			if d > 2e6 {
				time.Sleep(time.Duration(d - 15e5))
			} else {
				runtime.Gosched()
			}
		}
		if stopNow.Load() {
			actualEnd = time.Now()
			break
		}
		pw := takeIdle()
		switch {
		case pw != nil:
		case len(pool) < nw+*growMax:
			grown++
			pw = startWorker(true)
		default:
			// The pool has reached its limit: wait for a worker. The slot is
			// sent late, or counted as missed by the worker if it is more
			// than -miss-ms behind.
			waited++
			for pw == nil {
				time.Sleep(50 * time.Microsecond)
				pw = takeIdle()
			}
		}
		pw.ch <- slot{sched: t, id: stream[k]}
	}
	stopNow.Store(true)
	for _, pw := range pool {
		close(pw.ch)
	}
	wg.Wait()
	sideWG.Wait()
	refillWG.Wait()
	close(refills)
	// Only now: side and refill workers append to their slices of recs
	// until the waits above, and a reallocation here would lose them.
	recs = append(recs, readRecs...)
	sum["read_workers_added"], sum["read_workers_at_end"], sum["slots_waited_for_worker"] = grown, len(pool), waited
	if *stopFile != "" {
		sum["actual_end"] = float64(actualEnd.UnixNano()) / 1e9
	}

	// Measured-window read summary, from schedule and from send.
	var fromSched, fromSend, firstByte, firstBody []int64
	var offered, missed, lateN, failed int64
	for _, rs := range recs {
		for _, x := range rs {
			if x.kind != kRead || x.flags&fMeasured == 0 {
				continue
			}
			offered++
			switch {
			case x.flags&fMissed != 0:
				// A missed slot counts as the miss threshold, so missing
				// slots cannot improve the percentiles.
				missed++
				fromSched = append(fromSched, miss)
			case x.flags&fOK == 0:
				failed++
			default:
				fromSched = append(fromSched, x.done-x.sched)
				fromSend = append(fromSend, x.done-x.sent)
				firstByte = append(firstByte, x.first-x.sent)
				if x.firstBody != 0 {
					firstBody = append(firstBody, x.firstBody-x.sent)
				}
			}
			if x.flags&fLate != 0 {
				lateN++
			}
		}
	}
	// A phase is valid only if every measured slot was sent and answered
	// correctly, no slot waited for a worker, and at most 1% were sent
	// more than -late-ms after their time.
	valid := missed == 0 && failed == 0 && waited == 0 && C.stale.Load() == 0 && lateN*100 <= offered
	sum["measured"] = map[string]any{"offered": offered, "missed": missed, "late": lateN, "failed": failed, "valid": valid,
		"seconds": actualEnd.Sub(measure).Seconds(), "from_schedule": percentiles(fromSched), "from_send": percentiles(fromSend),
		"first_byte": percentiles(firstByte), "first_body": percentiles(firstBody)}
	return recs
}

func runPurge(sum map[string]any) [][]rec {
	h := newConn()
	recs := [][]rec{{}}
	affected := []int32{}
	out := []map[string]any{}
	for _, tag := range strings.Split(*purgeTags, ",") {
		ids := carriers(tag)
		x := rec{kind: kCovPurge, id: int32(len(ids))}
		x.sched = time.Now().UnixNano()
		h.purge(tag, len(ids), &x)
		recs[0] = append(recs[0], x)
		out = append(out, map[string]any{"tag": tag, "keys": len(ids), "status": x.status, "purged": x.obs, "retries": x.retries,
			"ack_ms": float64(x.done-x.sent) / 1e6, "ok": x.flags&fOK != 0})
		affected = append(affected, ids...)
	}
	sum["purges"] = out
	sum["affected"] = len(affected)
	if *noRefill {
		return recs
	}
	var next atomic.Int64
	rs := make([][]rec, *workers)
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			for {
				i := int(next.Add(1) - 1)
				if i >= len(affected) {
					return
				}
				x := rec{kind: kRefill, sched: time.Now().UnixNano()}
				h.getID(int(affected[i]), &x)
				rs[w] = append(rs[w], x)
			}
		}(w)
	}
	wg.Wait()
	return append(recs, rs...)
}

func runPurgeSynthetic(sum map[string]any) [][]rec {
	count := *synthCount
	prefix := *synthPrefix
	var next atomic.Int64
	recs := make([][]rec, *workers)
	lat := make([][]int64, *workers)
	began := time.Now()
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			var buf [24]byte
			for {
				i := int(next.Add(1) - 1)
				if i >= count {
					return
				}
				tag := string(appendDigits(append(buf[:0], prefix...), uint64(i), 8))
				x := rec{kind: kCovPurge, id: int32(i)}
				x.sched = time.Now().UnixNano()
				h.purgeUnversioned(tag, &x)
				recs[w] = append(recs[w], x)
				if x.flags&fOK != 0 {
					lat[w] = append(lat[w], x.done-x.sent)
				}
			}
		}(w)
	}
	wg.Wait()
	elapsed := time.Since(began).Seconds()
	all := make([]int64, 0, count)
	for _, l := range lat {
		all = append(all, l...)
	}
	sum["synthetic_count"], sum["prefix"] = count, prefix
	if elapsed > 0 {
		sum["purges_per_s"] = float64(len(all)) / elapsed
	}
	sum["latency"] = percentiles(all)
	return recs
}

func runPurgeClassGroups(sum map[string]any) [][]rec {
	c := uint8(parseClass(*purgeClassGrp))
	lim := N
	if *carriersLimit > 0 && *carriersLimit < lim {
		lim = *carriersLimit
	}
	groups := []int{}
	affected := []int32{}
	for g := 0; g < len(groupCov) && g*10 < lim; g++ {
		if groupCov[g] == c {
			groups = append(groups, g)
			for id := g * 10; id < g*10+10 && id < lim; id++ {
				affected = append(affected, int32(id))
			}
		}
	}
	var next atomic.Int64
	recs := make([][]rec, *workers)
	plat := make([][]int64, *workers)
	began := time.Now()
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			var buf [16]byte
			for {
				i := int(next.Add(1) - 1)
				if i >= len(groups) {
					return
				}
				g := groups[i]
				expect := min(lim, g*10+10) - g*10
				tag := string(appendDigits(append(buf[:0], 'g'), uint64(g), 7))
				x := rec{kind: kGroupPurge, id: int32(g)}
				x.sched = time.Now().UnixNano()
				h.purge(tag, expect, &x)
				recs[w] = append(recs[w], x)
				if x.flags&fOK != 0 {
					plat[w] = append(plat[w], x.done-x.sent)
				}
			}
		}(w)
	}
	wg.Wait()
	purgeSecs := time.Since(began).Seconds()
	allP := make([]int64, 0, len(groups))
	for _, l := range plat {
		allP = append(allP, l...)
	}
	sum["class"], sum["groups"], sum["affected"] = *purgeClassGrp, len(groups), len(affected)
	sum["purge_seconds"] = purgeSecs
	if purgeSecs > 0 {
		sum["purges_per_s"] = float64(len(allP)) / purgeSecs
	}
	sum["purge_latency"] = percentiles(allP)
	if *noRefill {
		return recs
	}
	rr := rand.New(rand.NewSource(streamSeed(*label + "/refill")))
	rr.Shuffle(len(affected), func(i, j int) { affected[i], affected[j] = affected[j], affected[i] })
	next.Store(0)
	rs := make([][]rec, *workers)
	rlat := make([][]int64, *workers)
	rbegan := time.Now()
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			for {
				i := int(next.Add(1) - 1)
				if i >= len(affected) {
					return
				}
				x := rec{kind: kRefill, sched: time.Now().UnixNano()}
				h.getID(int(affected[i]), &x)
				rs[w] = append(rs[w], x)
				if x.flags&fOK != 0 {
					rlat[w] = append(rlat[w], x.done-x.sent)
				}
			}
		}(w)
	}
	wg.Wait()
	refillSecs := time.Since(rbegan).Seconds()
	allR := make([]int64, 0, len(affected))
	for _, l := range rlat {
		allR = append(allR, l...)
	}
	sum["refill_seconds"] = refillSecs
	if refillSecs > 0 {
		sum["refill_rate_per_s"] = float64(len(allR)) / refillSecs
	}
	sum["refill_latency"] = percentiles(allR)
	return append(recs, rs...)
}

func runProbeRetention(sum map[string]any) [][]rec {
	ids := idsOf(*set)
	sum["set"], sum["ids"], sum["ids_sha256"] = *set, len(ids), hashIDs(ids)
	var next, hits, misses atomic.Int64
	recs := make([][]rec, *workers)
	lat := make([][]int64, *workers)
	var wg sync.WaitGroup
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			h := newConn()
			for {
				i := int(next.Add(1) - 1)
				if i >= len(ids) {
					return
				}
				r := rec{kind: kProbe}
				hit, miss := h.probeID(int(ids[i]), &r)
				r.sched = r.sent
				recs[w] = append(recs[w], r)
				if hit {
					hits.Add(1)
					lat[w] = append(lat[w], r.done-r.sent)
				} else if miss {
					misses.Add(1)
				}
			}
		}(w)
	}
	wg.Wait()
	all := []int64{}
	for _, l := range lat {
		all = append(all, l...)
	}
	hN, mN := hits.Load(), misses.Load()
	sum["hits"], sum["misses"] = hN, mN
	if len(ids) > 0 {
		sum["hit_pct"] = 100.0 * float64(hN) / float64(len(ids))
	}
	sum["latency"] = percentiles(all)
	return recs
}

func runClosed(sum map[string]any) [][]rec {
	start, measure, end := epoch(*startAt), epoch(*measureFrom), epoch(*endAt)
	var cohort []int32
	if strings.HasPrefix(*set, "cohort-groups:") {
		cohort = idsOf(*set)
		sum["cohort_size"], sum["cohort_sha256"] = len(cohort), hashIDs(cohort)
	}
	sum["set"] = *set
	recs := make([][]rec, *workers)
	time.Sleep(time.Until(start))
	var wg sync.WaitGroup
	hashes := make([]string, *workers)
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			r := rand.New(rand.NewSource(streamSeed(fmt.Sprintf("%s/closed/%d", *label, w))))
			h := newConn()
			ids := []int32{}
			for time.Now().Before(end) {
				var id int32
				switch {
				case *set == "hot":
					id = hot[r.Intn(len(hot))]
				case cohort != nil:
					id = cohort[r.Intn(len(cohort))]
				default:
					id = int32(r.Intn(N))
				}
				ids = append(ids, id)
				x := rec{kind: kClosed}
				h.getID(int(id), &x)
				x.sched = x.sent
				if x.sent >= measure.UnixNano() && x.done <= end.UnixNano() {
					x.flags |= fMeasured
				}
				recs[w] = append(recs[w], x)
			}
			hashes[w] = hashIDs(ids)
		}(w)
	}
	wg.Wait()
	var lat, firstByte, firstBody []int64
	var okN, bad int64
	for _, rs := range recs {
		for _, x := range rs {
			if x.flags&fMeasured == 0 {
				continue
			}
			if x.flags&fOK != 0 {
				okN++
				lat = append(lat, x.done-x.sent)
				firstByte = append(firstByte, x.first-x.sent)
				if x.firstBody != 0 {
					firstBody = append(firstBody, x.firstBody-x.sent)
				}
			} else {
				bad++
			}
		}
	}
	secs := end.Sub(measure).Seconds()
	sum["measured"] = map[string]any{"ok": okN, "failed": bad, "valid": bad == 0 && C.stale.Load() == 0, "seconds": secs,
		"throughput_rps": float64(okN) / secs, "latency": percentiles(lat),
		"first_byte": percentiles(firstByte), "first_body": percentiles(firstBody)}
	h := sha256.New()
	for _, x := range hashes {
		h.Write([]byte(x))
	}
	sum["stream_sha256"] = fmt.Sprintf("%x", h.Sum(nil))
	return recs
}

func main() {
	flag.Parse()
	if *bodyFlag < prefixLen {
		panic("-body-size is smaller than the 64-byte prefix")
	}
	bodySize = *bodyFlag
	buildLayout(*population)
	if *action == "serve" {
		serve()
		return
	}
	sum := map[string]any{"action": *action, "label": *label, "seed": *seed, "population": N, "workers": *workers,
		"target": *target, "fault": *fault, "hot": len(hot), "hot_sha256": hashIDs(hot)}
	if *action == "layout" {
		var counts [5]int
		for id := 0; id < N; id++ {
			counts[classOf(id)]++
		}
		cov := make([]byte, len(groupCov))
		copy(cov, groupCov)
		sum["class_keys"] = map[string]int{"c00": counts[0], "c05": counts[1], "c10": counts[2], "c25": counts[3], "c50": counts[4]}
		sum["group_class_sha256"] = fmt.Sprintf("%x", sha256.Sum256(cov))
		sum["pool_sha256"] = fmt.Sprintf("%x", sha256.Sum256(pool))
		sum["example_tags"] = []string{string(appendTags(nil, 0)), string(appendTags(nil, N-1))}
		firstID, firstGroup := map[string]any{}, map[string]any{}
		for _, c := range covName {
			firstID[c], firstGroup[c] = nil, nil
		}
		for id := N - 1; id >= 0; id-- {
			firstID[covName[classOf(id)]] = id
			if id%10 == 0 && id+9 < N {
				firstGroup[covName[classOf(id)]] = id / 10
			}
		}
		sum["first_id_by_class"], sum["first_group_by_class"] = firstID, firstGroup
		if *idsOut != "" {
			var b strings.Builder
			for _, id := range hot {
				fmt.Fprintf(&b, "%d\n", id)
			}
			os.WriteFile(*idsOut, []byte(b.String()), 0o644)
		}
		if *groupCovOut != "" {
			buf := make([]byte, len(groupCov))
			for i, c := range groupCov {
				buf[i] = '0' + c
			}
			os.WriteFile(*groupCovOut, buf, 0o644)
		}
		json.NewEncoder(os.Stdout).Encode(sum)
		return
	}
	acked = newVset(N)
	loadAcked()
	cpu0 := rusage()
	began := time.Now()
	var recs [][]rec
	switch *action {
	case "fill":
		recs = runFill(sum)
	case "read":
		recs = runRead(sum)
	case "paced":
		recs = runPaced(sum)
	case "closed":
		recs = runClosed(sum)
	case "purge":
		recs = runPurge(sum)
	case "purge-synthetic":
		recs = runPurgeSynthetic(sum)
	case "purge-class-groups":
		recs = runPurgeClassGroups(sum)
	case "probe-retention":
		recs = runProbeRetention(sum)
	default:
		panic("unknown action " + *action)
	}
	writeRecords(recs)
	n := 0
	for _, rs := range recs {
		n += len(rs)
	}
	sum["records"] = n
	sum["elapsed_seconds"] = time.Since(began).Seconds()
	sum["driver_cpu_seconds"] = rusage() - cpu0
	for k, v := range map[string]*atomic.Int64{"ok": &C.ok, "errors": &C.errs, "stale": &C.stale, "xkey_leaks": &C.leak,
		"bad_bodies": &C.badBody, "missed": &C.missed, "late": &C.late, "purge_failures": &C.purgeFail,
		"purge_retries": &C.purgeRetries, "purge_count_mismatches": &C.purgeCount, "reconnects": &C.reconnects,
		"response_body_bytes": &C.bodyBytes} {
		sum[k] = v.Load()
	}
	if *fillCountFailed && *action == "fill" {
		sum["fill_failed"] = failedFetch.total.Load()
		sum["fill_failed_transport"] = failedFetch.transport.Load()
		sum["fill_failed_truncated"] = failedFetch.truncated.Load()
		sum["fill_failed_status"] = failedFetch.status.Load()
		codes := map[string]int64{}
		for c, n := range failedFetch.codes {
			codes[strconv.Itoa(c)] = n
		}
		sum["fill_failed_status_codes"] = codes
	}
	json.NewEncoder(os.Stdout).Encode(sum)
	if C.errs.Load() != 0 || C.stale.Load() != 0 || C.leak.Load() != 0 || C.purgeFail.Load() != 0 {
		os.Exit(1)
	}
}
