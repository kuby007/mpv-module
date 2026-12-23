// MuseTV 磁力模块自写 Go 外壳（clean-room）：
// C ABI 与宿主 LabMagnet/LabMagnetService 既有契约一致
// （dm_* 十函数、JSON 快照、本机 HTTP Range 流），引擎为
// anacrolix/torrent（MPL-2.0，随包附 LICENSE）。
//
// 与旧市场包的关键差异（治本点）：
//   - dm_init 幂等：重复 init 直接回 ready，不报错、不崩；
//   - dm_stop/dm_dispose 只停会话、引擎与 HTTP 服务常驻，
//     停后可直接 dm_parse 新会话，也可再 dm_init（幂等）；
//   - 全部导出函数 recover 兜底，原生层不把宿主进程带崩；
//   - 会话按 infoHash 句柄管理，重复 parse 同磁力复用。
package main

/*
#include <stdlib.h>
#include <string.h>
*/
import "C"

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
	"unsafe"

	"github.com/anacrolix/torrent"
	"github.com/anacrolix/torrent/metainfo"
)

// publicTrackers 公共 tracker（与磁力自带 tr= 合并）。
var publicTrackers = []string{
	"udp://tracker.opentrackr.org:1337/announce",
	"udp://open.stealth.si:80/announce",
	"udp://tracker.torrent.eu.org:451/announce",
	"udp://exodus.desync.com:6969/announce",
	"udp://tracker.moeking.me:6969/announce",
	"https://tracker.tamersunion.org:443/announce",
}

const (
	abiVersion    = 1
	moduleVersion = "1.1.2"
	engineName    = "anacrolix/torrent"
)

type fileEntry struct {
	Index int    `json:"index"`
	Name  string `json:"name"`
	Size  int64  `json:"size"`
	Ext   string `json:"ext"`
	// Completed 已校验落盘字节（离线直下进度口径，
	// 非顺序流已拷贝字节）；Path 为 saveDir 内相对路径，
	// 宿主完成拷贝成品时定位文件，须做目录内校验。
	Completed int64  `json:"completed"`
	Path      string `json:"path,omitempty"`
}

type snapshot struct {
	State     string      `json:"state"`
	Error     string      `json:"error"`
	Handle    string      `json:"handle,omitempty"`
	ID        string      `json:"id,omitempty"`
	InfoHash  string      `json:"infoHash,omitempty"`
	Ready     bool        `json:"ready"`
	Files     []fileEntry `json:"files,omitempty"`
	Total     int64       `json:"total"`
	Peers     int         `json:"peers"`
	Progress  float64     `json:"progress"`
	DownRate  int64       `json:"downRate"`
	URL       string      `json:"url,omitempty"`
	StreamURL string      `json:"streamUrl,omitempty"`
	Version   string      `json:"version,omitempty"`
	Engine    string      `json:"engine,omitempty"`
	ABI       int         `json:"abi,omitempty"`
}

type session struct {
	handle string
	magnet string
	t      *torrent.Torrent
	// 速率估算：上次采样字节与时刻
	lastBytes int64
	lastAt    time.Time
	downRate  int64
}

type engine struct {
	mu       sync.Mutex
	client   *torrent.Client
	saveDir  string
	sessions map[string]*session
	streams  map[string]*streamTarget
	server   *http.Server
	port     int
}

type streamTarget struct {
	sess  *session
	index int
}

var eng = &engine{
	sessions: map[string]*session{},
	streams:  map[string]*streamTarget{},
}

func main() {}

// ---------- JSON 回包 ----------

func reply(s snapshot) *C.char {
	b, err := json.Marshal(s)
	if err != nil {
		b = []byte(`{"state":"error","error":"json marshal failed"}`)
	}
	return C.CString(string(b))
}

func errReply(format string, args ...any) *C.char {
	return reply(snapshot{State: "error", Error: fmt.Sprintf(format, args...)})
}

// guard 把 panic 收成 error 快照，绝不崩宿主进程。
func guard(fn func() *C.char) (out *C.char) {
	defer func() {
		if r := recover(); r != nil {
			out = errReply("magnet engine panic: %v", r)
		}
	}()
	return fn()
}

func goStr(p *C.char) string {
	if p == nil {
		return ""
	}
	return C.GoString(p)
}

// ---------- 引擎生命周期 ----------

// ensureClientLocked 幂等建引擎：已建直接回 nil。
func (e *engine) ensureClientLocked(saveDir string) error {
	if e.client != nil {
		return nil
	}
	if saveDir == "" {
		return fmt.Errorf("saveDir empty")
	}
	if err := os.MkdirAll(saveDir, 0o755); err != nil {
		return fmt.Errorf("saveDir mkdir: %w", err)
	}
	cfg := torrent.NewDefaultClientConfig()
	cfg.DataDir = saveDir
	cfg.ListenPort = 0 // 随机端口，避免残留占用
	cfg.NoUpload = false
	cfg.DisableIPv6 = false
	// 冷门种 peer 少：放宽单种连接上限多抓 peer
	// （默认 established 50/half-open 25，下载尤甚）
	cfg.EstablishedConnsPerTorrent = 100
	cfg.HalfOpenConnsPerTorrent = 50
	// 边下边播优先：允许无 tracker 时靠 DHT/PEX 找种（默认开）
	client, err := torrent.NewClient(cfg)
	if err != nil {
		return fmt.Errorf("torrent client: %w", err)
	}
	e.client = client
	e.saveDir = saveDir
	if err := e.startServerLocked(); err != nil {
		client.Close()
		e.client = nil
		return err
	}
	return nil
}

func (e *engine) startServerLocked() error {
	if e.server != nil {
		return nil
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return fmt.Errorf("stream listen: %w", err)
	}
	e.port = ln.Addr().(*net.TCPAddr).Port
	mux := http.NewServeMux()
	mux.HandleFunc("/stream/", e.serveStream)
	e.server = &http.Server{Handler: mux}
	go func() { _ = e.server.Serve(ln) }()
	return nil
}

func (e *engine) serveStream(w http.ResponseWriter, r *http.Request) {
	token := strings.TrimPrefix(r.URL.Path, "/stream/")
	e.mu.Lock()
	target := e.streams[token]
	e.mu.Unlock()
	if target == nil || target.sess == nil || target.sess.t == nil {
		http.NotFound(w, r)
		return
	}
	t := target.sess.t
	select {
	case <-t.GotInfo():
	case <-time.After(20 * time.Second):
		http.Error(w, "metadata not ready", http.StatusServiceUnavailable)
		return
	case <-r.Context().Done():
		return
	}
	files := t.Files()
	if target.index < 0 || target.index >= len(files) {
		http.NotFound(w, r)
		return
	}
	f := files[target.index]
	reader := f.NewReader()
	defer reader.Close()
	if r.URL.Query().Get("dl") == "1" {
		// 离线下载：全文件预读窗口并行抓片。播放的
		// 窗口顺序消费是下载 0B/s/极慢主因之一：
		// 窗口外分片不请求，速度被单片延迟锁死。
		f.Download()
		reader.SetReadahead(f.Length())
	} else {
		// 播放不 Download() 全文件：3G+ 全片同优先级
		// 稀释 peer 请求，首片/索引片排队等整片校验，
		// 起播被播放器读超时杀。只抓 reader 窗口，
		// 窗口放宽 32MB 覆盖大片长种子的首片+预读。
		reader.SetReadahead(32 << 20)
	}
	// ServeContent 处理 Range/206/416，reader 为 ReadSeeker
	http.ServeContent(w, r, filepath.Base(f.DisplayPath()),
		time.Time{}, reader)
}

// warmHeadTail 起播前并行预热文件头与尾：播放器探
// 容器索引（mkv cues/mp4 moov 常在尾）要 seek 尾部，
// 大文件尾片没抓时首帧等整片校验+慢 peer 必超时。
// 双 reader 各读 1 字节触发对应片最高优先抓取，
// 不阻塞 dm_start 回包（宿主 START 超时 10s）。
func warmHeadTail(f *torrent.File) {
	length := f.Length()
	if length <= 0 {
		return
	}
	for _, off := range []int64{0, length - 1} {
		go func(off int64) {
			defer func() { _ = recover() }()
			reader := f.NewReader()
			defer reader.Close()
			reader.SetReadahead(4 << 20)
			if _, err := reader.Seek(off, 0); err != nil {
				return
			}
			buf := make([]byte, 1)
			_, _ = reader.Read(buf)
		}(off)
	}
}

// ---------- 快照 ----------

func (e *engine) snapshotLocked(s *session) snapshot {
	snap := snapshot{
		State:    "starting",
		Handle:   s.handle,
		ID:       s.handle,
		InfoHash: s.handle,
	}
	if s.t == nil {
		return snap
	}
	stats := s.t.Stats()
	snap.Peers = stats.ActivePeers
	// 速率：BytesReadUsefulData 差分
	now := time.Now()
	bytes := stats.BytesReadUsefulData.Int64()
	if !s.lastAt.IsZero() {
		if dt := now.Sub(s.lastAt).Seconds(); dt >= 0.5 {
			if bytes >= s.lastBytes {
				s.downRate = int64(float64(bytes-s.lastBytes) / dt)
			}
			s.lastBytes = bytes
			s.lastAt = now
		}
	} else {
		s.lastBytes = bytes
		s.lastAt = now
	}
	snap.DownRate = s.downRate
	select {
	case <-s.t.GotInfo():
	default:
		return snap
	}
	snap.State = "ready"
	snap.Ready = true
	files := s.t.Files()
	snap.Files = make([]fileEntry, 0, len(files))
	var total, done int64
	for i, f := range files {
		name := f.DisplayPath()
		snap.Files = append(snap.Files, fileEntry{
			Index:     i,
			Name:      name,
			Size:      f.Length(),
			Ext:       strings.TrimPrefix(strings.ToLower(filepath.Ext(name)), "."),
			Completed: f.BytesCompleted(),
			Path:      f.Path(),
		})
		total += f.Length()
		done += f.BytesCompleted()
	}
	snap.Total = total
	if total > 0 {
		snap.Progress = float64(done) / float64(total)
	}
	return snap
}

func normalizeMagnet(raw string) string {
	s := strings.TrimSpace(raw)
	if strings.HasPrefix(strings.ToLower(s), "magnet:") {
		return s
	}
	// 裸 infoHash（40 hex / 32 base32）补磁力头
	if len(s) == 40 || len(s) == 32 {
		return "magnet:?xt=urn:btih:" + s
	}
	return s
}

// ---------- C ABI 导出 ----------

//export dm_abi_version
func dm_abi_version() C.int { return abiVersion }

//export dm_version
func dm_version() *C.char {
	return reply(snapshot{
		State: "ready", Version: moduleVersion,
		Engine: engineName, ABI: abiVersion,
	})
}

//export dm_init
func dm_init(saveDir *C.char, optionsJSON *C.char) *C.char {
	return guard(func() *C.char {
		eng.mu.Lock()
		defer eng.mu.Unlock()
		// 幂等：引擎已在直接 ready（saveDir 变化也不重建，
		// 数据目录以首次为准，避免会话/文件表失效）
		if err := eng.ensureClientLocked(goStr(saveDir)); err != nil {
			return errReply("dm_init: %v", err)
		}
		return reply(snapshot{
			State: "ready", Ready: true,
			Version: moduleVersion, Engine: engineName,
			ABI: abiVersion,
		})
	})
}

//export dm_parse
func dm_parse(magnet *C.char) *C.char {
	return guard(func() *C.char {
		raw := normalizeMagnet(goStr(magnet))
		if raw == "" {
			return errReply("dm_parse: empty magnet")
		}
		spec, err := torrent.TorrentSpecFromMagnetUri(raw)
		if err != nil {
			return errReply("dm_parse: %v", err)
		}
		// 源站磁力常不带 tr=，只靠 DHT/PEX 冷启动找
		// peer 极慢（播放靠首片优先勉强起播，下载整
		// 文件暴露无遗）。补公共 tracker 与磁力自带
		// 合并，anacrolix 内部去重。
		spec.Trackers = append(spec.Trackers, publicTrackers)
		handle := spec.InfoHash.HexString()
		eng.mu.Lock()
		defer eng.mu.Unlock()
		if eng.client == nil {
			return errReply("dm_parse: engine not initialized")
		}
		if s, ok := eng.sessions[handle]; ok && s.t != nil {
			return reply(eng.snapshotLocked(s))
		}
		t, _, err := eng.client.AddTorrentSpec(spec)
		if err != nil {
			return errReply("dm_parse: %v", err)
		}
		s := &session{handle: handle, magnet: raw, t: t}
		eng.sessions[handle] = s
		return reply(eng.snapshotLocked(s))
	})
}

func lookup(handle string) *session {
	eng.mu.Lock()
	defer eng.mu.Unlock()
	return eng.sessions[strings.ToLower(strings.TrimSpace(handle))]
}

//export dm_poll
func dm_poll(handle *C.char) *C.char {
	return guard(func() *C.char {
		s := lookup(goStr(handle))
		if s == nil {
			return errReply("dm_poll: unknown handle")
		}
		eng.mu.Lock()
		defer eng.mu.Unlock()
		return reply(eng.snapshotLocked(s))
	})
}

//export dm_start
func dm_start(handle *C.char, fileIndex C.int) *C.char {
	return guard(func() *C.char {
		s := lookup(goStr(handle))
		if s == nil || s.t == nil {
			return errReply("dm_start: unknown handle")
		}
		// 等元数据（有界，宿主 START 超时 10s 内回）
		select {
		case <-s.t.GotInfo():
		case <-time.After(8 * time.Second):
			return errReply("dm_start: metadata not ready")
		}
		files := s.t.Files()
		idx := int(fileIndex)
		if idx < 0 || idx >= len(files) {
			return errReply("dm_start: file index %d out of range", idx)
		}
		warmHeadTail(files[idx])
		// 同会话同文件复用 token，流地址稳定（切核续播）
		eng.mu.Lock()
		token := ""
		for tk, target := range eng.streams {
			if target.sess == s && target.index == idx {
				token = tk
				break
			}
		}
		if token == "" {
			buf := make([]byte, 16)
			if _, err := rand.Read(buf); err != nil {
				eng.mu.Unlock()
				return errReply("dm_start: token: %v", err)
			}
			token = hex.EncodeToString(buf)
			eng.streams[token] = &streamTarget{sess: s, index: idx}
		}
		port := eng.port
		snap := eng.snapshotLocked(s)
		eng.mu.Unlock()
		snap.URL = fmt.Sprintf("http://127.0.0.1:%d/stream/%s", port, token)
		snap.StreamURL = snap.URL
		return reply(snap)
	})
}

// dm_download 离线直下（1.1.2）：只下目标文件全部分片
// （anacrolix File.Download，稀有片优先并行抓取），不经
// 本机 HTTP 顺序流拷贝。此前宿主以 FileDownloader 顺序读
// 流落成品：早期分片缺失时整链停在 0B/s，后段分片已到
// 也用不上，慢种/冷门种下载远差于正常 BT 客户端。宿主
// 轮询 dm_poll 的 files[].completed 报进度，完成
// （completed>=size）后按 files[].path 拷贝成品。
//
//export dm_download
func dm_download(handle *C.char, fileIndex C.int) *C.char {
	return guard(func() *C.char {
		s := lookup(goStr(handle))
		if s == nil || s.t == nil {
			return errReply("dm_download: unknown handle")
		}
		select {
		case <-s.t.GotInfo():
		case <-time.After(8 * time.Second):
			return errReply("dm_download: metadata not ready")
		}
		files := s.t.Files()
		idx := int(fileIndex)
		if idx < 0 || idx >= len(files) {
			return errReply("dm_download: file index %d out of range", idx)
		}
		files[idx].Download()
		eng.mu.Lock()
		defer eng.mu.Unlock()
		return reply(eng.snapshotLocked(s))
	})
}

//export dm_stats
func dm_stats(handle *C.char) *C.char {
	return guard(func() *C.char {
		s := lookup(goStr(handle))
		if s == nil {
			return errReply("dm_stats: unknown handle")
		}
		eng.mu.Lock()
		defer eng.mu.Unlock()
		return reply(eng.snapshotLocked(s))
	})
}

func dropSession(handle string, deleteMedia bool) {
	key := strings.ToLower(strings.TrimSpace(handle))
	eng.mu.Lock()
	s := eng.sessions[key]
	delete(eng.sessions, key)
	for tk, target := range eng.streams {
		if target.sess == s {
			delete(eng.streams, tk)
		}
	}
	saveDir := eng.saveDir
	eng.mu.Unlock()
	if s == nil || s.t == nil {
		return
	}
	var paths []string
	select {
	case <-s.t.GotInfo():
		for _, f := range s.t.Files() {
			paths = append(paths, filepath.Join(saveDir, f.Path()))
		}
	default:
	}
	s.t.Drop()
	if deleteMedia {
		for _, p := range paths {
			// 只删 saveDir 内文件，防路径逃逸
			if strings.HasPrefix(p, filepath.Clean(saveDir)+string(os.PathSeparator)) {
				_ = os.Remove(p)
			}
		}
	}
	// 引擎与 HTTP 服务常驻：停后可直接 parse/init，不关引擎
}

//export dm_stop
func dm_stop(handle *C.char, deleteMedia C.int) {
	defer func() { _ = recover() }()
	dropSession(goStr(handle), deleteMedia != 0)
}

//export dm_dispose
func dm_dispose(handle *C.char) {
	defer func() { _ = recover() }()
	dropSession(goStr(handle), false)
}

//export dm_free
func dm_free(ptr *C.char) {
	if ptr != nil {
		C.free(unsafe.Pointer(ptr))
	}
}

// 引用 metainfo 防未用导入（InfoHash 类型来源说明）
var _ metainfo.Hash
