//go:build windows && 386

// Dead Cells item trainer (Steam, Windows build of the game; works under Proton/Wine).
// Injects dctrainer.dll into deadcells.exe and serves a local web UI.
package main

import (
	"bufio"
	_ "embed"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"hash/crc32"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

//go:embed dctrainer.dll
var dllBytes []byte

//go:embed ui.html
var uiHTML []byte

const pipeName = `\\.\pipe\dctrainer-v4` // must match PIPE_NAME in dll/dctrainer.c

var (
	k32                  = syscall.NewLazyDLL("kernel32.dll")
	pSnapshot            = k32.NewProc("CreateToolhelp32Snapshot")
	pFirst               = k32.NewProc("Process32FirstW")
	pNext                = k32.NewProc("Process32NextW")
	pVirtualAllocEx      = k32.NewProc("VirtualAllocEx")
	pWriteProcessMemory  = k32.NewProc("WriteProcessMemory")
	pCreateRemoteThread  = k32.NewProc("CreateRemoteThread")
	pQueryFullImageNameW = k32.NewProc("QueryFullProcessImageNameW")
	pLoadLibraryW        = k32.NewProc("LoadLibraryW")
)

type procEntry struct {
	Size, Usage, PID        uint32
	HeapID                  uintptr
	ModuleID, Threads, PPID uint32
	PriClass                int32
	Flags                   uint32
	Exe                     [260]uint16
}

func findGame() (uint32, error) {
	h, _, _ := pSnapshot.Call(2, 0)
	if h == uintptr(syscall.InvalidHandle) {
		return 0, errors.New("process snapshot failed")
	}
	defer syscall.CloseHandle(syscall.Handle(h))
	var e procEntry
	e.Size = uint32(unsafe.Sizeof(e))
	for r, _, _ := pFirst.Call(h, uintptr(unsafe.Pointer(&e))); r != 0; r, _, _ = pNext.Call(h, uintptr(unsafe.Pointer(&e))) {
		n := strings.ToLower(syscall.UTF16ToString(e.Exe[:]))
		if n == "deadcells.exe" || n == "deadcells_gl.exe" {
			return e.PID, nil
		}
	}
	return 0, errors.New("Dead Cells is not running")
}

func gameDir(pid uint32) (string, error) {
	h, err := syscall.OpenProcess(0x1000, false, pid) // QUERY_LIMITED_INFORMATION
	if err != nil {
		return "", err
	}
	defer syscall.CloseHandle(h)
	buf := make([]uint16, 1024)
	n := uint32(len(buf))
	if r, _, err := pQueryFullImageNameW.Call(uintptr(h), 0, uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&n))); r == 0 {
		return "", err
	}
	return filepath.Dir(syscall.UTF16ToString(buf[:n])), nil
}

func inject(pid uint32) error {
	// versioned file name: avoids clashing with an older DLL still loaded by the game
	dll := filepath.Join(os.TempDir(), fmt.Sprintf("dctrainer-%08x.dll", crc32.ChecksumIEEE(dllBytes)))
	if _, err := os.Stat(dll); err != nil {
		if err := os.WriteFile(dll, dllBytes, 0o644); err != nil {
			return err
		}
	}
	h, err := syscall.OpenProcess(0x1F0FFF, false, pid)
	if err != nil {
		return fmt.Errorf("OpenProcess: %w (run as the same user as the game)", err)
	}
	defer syscall.CloseHandle(h)
	path, _ := syscall.UTF16FromString(dll)
	size := uintptr(len(path) * 2)
	mem, _, err := pVirtualAllocEx.Call(uintptr(h), 0, size, 0x3000, 0x04)
	if mem == 0 {
		return fmt.Errorf("VirtualAllocEx: %w", err)
	}
	if r, _, err := pWriteProcessMemory.Call(uintptr(h), mem, uintptr(unsafe.Pointer(&path[0])), size, 0); r == 0 {
		return fmt.Errorf("WriteProcessMemory: %w", err)
	}
	// the injector is x86, so its LoadLibraryW address is valid in the x86 game process
	th, _, err := pCreateRemoteThread.Call(uintptr(h), 0, 0, pLoadLibraryW.Addr(), mem, 0, 0)
	if th == 0 {
		return fmt.Errorf("CreateRemoteThread: %w", err)
	}
	defer syscall.CloseHandle(syscall.Handle(th))
	syscall.WaitForSingleObject(syscall.Handle(th), 10000)
	return nil
}

// ---------- pipe client ----------
type pipeClient struct {
	mu sync.Mutex
	f  *os.File
	r  *bufio.Reader
}

func (p *pipeClient) Send(cmd string) (string, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	for try := 0; try < 2; try++ {
		if p.f == nil {
			f, err := openPipe(3 * time.Second)
			if err != nil {
				return "", fmt.Errorf("trainer not connected to the game (%v)", err)
			}
			p.f, p.r = f, bufio.NewReaderSize(f, 1<<16)
		}
		if _, err := p.f.WriteString(cmd + "\n"); err == nil {
			if line, err := p.r.ReadString('\n'); err == nil {
				line = strings.TrimSpace(line)
				if strings.HasPrefix(line, "ERR ") {
					return "", errors.New(line[4:])
				}
				return strings.TrimPrefix(strings.TrimPrefix(line, "OK"), " "), nil
			}
		}
		p.f.Close()
		p.f = nil
	}
	return "", errors.New("lost connection to the game")
}

var pWaitNamedPipeW = k32.NewProc("WaitNamedPipeW")

// opens the pipe with retries: the DLL needs a few ms to recreate the instance between clients
func openPipe(timeout time.Duration) (*os.File, error) {
	name, _ := syscall.UTF16PtrFromString(pipeName)
	deadline := time.Now().Add(timeout)
	for {
		f, err := os.OpenFile(pipeName, os.O_RDWR, 0)
		if err == nil {
			return f, nil
		}
		if time.Now().After(deadline) {
			return nil, err
		}
		pWaitNamedPipeW.Call(uintptr(unsafe.Pointer(name)), 200)
		time.Sleep(20 * time.Millisecond)
	}
}

func pipeAlive() bool {
	f, err := os.OpenFile(pipeName, os.O_RDWR, 0)
	if err != nil {
		return errors.Is(err, syscall.Errno(231)) // ERROR_PIPE_BUSY: exists, already has a client
	}
	f.Close()
	return true
}

// ---------- app state ----------
type app struct {
	pipe    pipeClient
	mu      sync.Mutex
	catalog *Catalog
	dir     string
	lang    string
}

func (a *app) connect() (string, error) {
	pid, err := findGame()
	if err != nil {
		return "", err
	}
	a.mu.Lock()
	if a.catalog == nil {
		dir := a.dir
		if dir == "" {
			if dir, err = gameDir(pid); err != nil {
				a.mu.Unlock()
				return "", err
			}
		}
		c, err := LoadCatalog(dir, a.lang)
		if err != nil {
			a.mu.Unlock()
			return "", fmt.Errorf("reading res.pak: %w", err)
		}
		a.catalog, a.dir = c, dir
	}
	a.mu.Unlock()
	if !pipeAlive() {
		if err := inject(pid); err != nil {
			return "", err
		}
		for i := 0; i < 50 && !pipeAlive(); i++ {
			time.Sleep(100 * time.Millisecond)
		}
	}
	// the DLL needs a few seconds to scan memory
	for i := 0; i < 120; i++ {
		st, err := a.pipe.Send("STATUS")
		if err == nil {
			return st, nil
		}
		if !strings.Contains(err.Error(), "scanning") && !strings.Contains(err.Error(), "starting") {
			return "", err
		}
		time.Sleep(250 * time.Millisecond)
	}
	return "", errors.New("timed out starting the trainer")
}

func writeJSON(w http.ResponseWriter, v any, err error) {
	w.Header().Set("Content-Type", "application/json")
	if err != nil {
		w.WriteHeader(400)
		json.NewEncoder(w).Encode(map[string]string{"error": err.Error()})
		return
	}
	json.NewEncoder(w).Encode(v)
}

func clean(s string) string { // strips protocol separators from ids
	return strings.Map(func(r rune) rune {
		if r == ' ' || r == ',' || r == '\n' || r == '\r' {
			return -1
		}
		return r
	}, s)
}

func split(s string) []string {
	if s == "" || s == "-" {
		return []string{}
	}
	return strings.Split(s, ",")
}

func main() {
	addr := flag.String("addr", "127.0.0.1:47777", "UI listen address")
	dir := flag.String("game", "", "Dead Cells folder (default: detected from the running process)")
	lang := flag.String("lang", "en", "item/affix language: en, pt, de, es, fr, it, ru, ja, ko, zh, tr...")
	noBrowser := flag.Bool("no-browser", false, "do not open the browser")
	flag.Parse()
	a := &app{dir: *dir, lang: *lang}

	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Write(uiHTML)
	})
	mux.HandleFunc("/api/connect", func(w http.ResponseWriter, r *http.Request) {
		st, err := a.connect()
		writeJSON(w, map[string]string{"status": st}, err)
	})
	mux.HandleFunc("/api/catalog", func(w http.ResponseWriter, r *http.Request) {
		a.mu.Lock()
		c := a.catalog
		a.mu.Unlock()
		if c == nil {
			writeJSON(w, nil, errors.New("connect first"))
			return
		}
		writeJSON(w, c, nil)
	})
	mux.HandleFunc("/icons.png", func(w http.ResponseWriter, r *http.Request) {
		a.mu.Lock()
		c := a.catalog
		a.mu.Unlock()
		if c == nil || c.atlas == nil {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Content-Type", "image/png")
		w.Header().Set("Cache-Control", "max-age=3600")
		w.Write(c.atlas)
	})
	mux.HandleFunc("/api/unlocked", func(w http.ResponseWriter, r *http.Request) {
		a.mu.Lock()
		c := a.catalog
		a.mu.Unlock()
		if c == nil {
			writeJSON(w, nil, errors.New("connect first"))
			return
		}
		ids := make([]string, len(c.Items))
		for i, it := range c.Items {
			ids[i] = clean(it.ID)
		}
		res, err := a.pipe.Send("UNLOCKED " + strings.Join(ids, ","))
		writeJSON(w, split(res), err)
	})
	mux.HandleFunc("/api/affixes", func(w http.ResponseWriter, r *http.Request) {
		var q struct {
			Item    string   `json:"item"`
			Affixes []string `json:"affixes"`
		}
		if err := json.NewDecoder(r.Body).Decode(&q); err != nil {
			writeJSON(w, nil, err)
			return
		}
		for i := range q.Affixes {
			q.Affixes[i] = clean(q.Affixes[i])
		}
		res, err := a.pipe.Send(fmt.Sprintf("AFFIXES %s %s", clean(q.Item), strings.Join(q.Affixes, ",")))
		writeJSON(w, split(res), err)
	})
	mux.HandleFunc("/api/spawn", func(w http.ResponseWriter, r *http.Request) {
		var q struct {
			Item      string   `json:"item"`
			Level     int      `json:"level"`
			Legendary bool     `json:"legendary"`
			Random    bool     `json:"random"`
			Affixes   []string `json:"affixes"`
			Count     int      `json:"count"`
		}
		if err := json.NewDecoder(r.Body).Decode(&q); err != nil {
			writeJSON(w, nil, err)
			return
		}
		mode, leg, afx := "m", 0, "-"
		if q.Random {
			mode = "r"
		}
		if q.Legendary {
			leg = 1
		}
		var list []string
		for _, s := range q.Affixes {
			if s = clean(s); s != "" {
				list = append(list, s)
			}
		}
		if len(list) > 0 {
			afx = strings.Join(list, ",")
		}
		res, err := a.pipe.Send(fmt.Sprintf("SPAWN %s %d %d %s %s %d", clean(q.Item), q.Level, leg, mode, afx, q.Count))
		writeJSON(w, map[string]string{"result": res}, err)
	})

	// run cheats: whitelisted commands forwarded to the DLL
	cheatArgs := map[string]func(q map[string]any) (string, bool){
		"RES": func(q map[string]any) (string, bool) {
			k, _ := q["kind"].(string)
			d, ok := q["delta"].(float64)
			return fmt.Sprintf("%s %d", clean(k), int(d)), ok && (k == "gold" || k == "cells" || k == "kills")
		},
		"STATS": func(q map[string]any) (string, bool) {
			b, _ := q["b"].(float64)
			t, _ := q["t"].(float64)
			s, _ := q["s"].(float64)
			return fmt.Sprintf("%d %d %d", int(b), int(t), int(s)), true
		},
		"GOD": func(q map[string]any) (string, bool) {
			on, ok := q["on"].(bool)
			if on {
				return "1", ok
			}
			return "0", ok
		},
		"HEAL":   func(map[string]any) (string, bool) { return "", true },
		"FLASKS": func(map[string]any) (string, bool) { return "", true },
		"CURSE":  func(map[string]any) (string, bool) { return "", true },
	}
	mux.HandleFunc("/api/cheat", func(w http.ResponseWriter, r *http.Request) {
		var q map[string]any
		if err := json.NewDecoder(r.Body).Decode(&q); err != nil {
			writeJSON(w, nil, err)
			return
		}
		cmd, _ := q["cmd"].(string)
		f, ok := cheatArgs[cmd]
		if !ok {
			writeJSON(w, nil, errors.New("unknown command"))
			return
		}
		args, ok := f(q)
		if !ok {
			writeJSON(w, nil, errors.New("bad arguments"))
			return
		}
		res, err := a.pipe.Send(strings.TrimSpace(cmd + " " + args))
		writeJSON(w, map[string]string{"result": res}, err)
	})
	mux.HandleFunc("/api/state", func(w http.ResponseWriter, r *http.Request) {
		res, err := a.pipe.Send("STATE")
		st := map[string]int{}
		for _, kv := range strings.Fields(res) {
			if k, v, ok := strings.Cut(kv, "="); ok {
				n := 0
				fmt.Sscanf(v, "%d", &n)
				st[k] = n
			}
		}
		writeJSON(w, st, err)
	})

	ln, err := net.Listen("tcp", *addr)
	if err != nil {
		if ln, err = net.Listen("tcp", "127.0.0.1:0"); err != nil {
			log.Fatal(err)
		}
	}
	url := "http://" + ln.Addr().String()
	fmt.Println("Dead Cells trainer running at", url, "(close this window to quit)")
	if !*noBrowser {
		exec.Command("rundll32", "url.dll,FileProtocolHandler", url).Start()
	}
	log.Fatal(http.Serve(ln, mux))
}
