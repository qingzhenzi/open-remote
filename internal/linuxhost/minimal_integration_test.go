// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

package linuxhost

import (
	"bufio"
	"context"
	"encoding/json"
	"io"
	"net/http/httptest"
	"os"
	"os/exec"
	"testing"
	"time"

	"github.com/pepedd864/open-remote/internal/agent"
	"github.com/pepedd864/open-remote/internal/hostio"
	"github.com/pepedd864/open-remote/internal/signal"
	"github.com/pepedd864/open-remote/internal/viewer"
)

// TestMinimalProfileEndToEndWithRealWorker drives the real Linux GUI agent
// and native worker (portal capture on Wayland, X11 otherwise) against a
// loopback viewer peer. It verifies that a Minimal host serves viewing,
// control input and clipboard sync, while microphone, gamepad, unlock,
// app launch and file transfer stay unavailable even when the approval
// requests them.
//
// Requires a graphical session. Set
// OPENREMOTE_IT_WORKER=/path/to/open-remote-linux-worker to run.
func TestMinimalProfileEndToEndWithRealWorker(t *testing.T) {
	workerPath := os.Getenv("OPENREMOTE_IT_WORKER")
	if workerPath == "" {
		t.Skip("set OPENREMOTE_IT_WORKER to the built open-remote-linux-worker to run")
	}
	if _, err := os.Stat(workerPath); err != nil {
		t.Skipf("worker not found: %v", err)
	}
	if dir := os.Getenv("OPENREMOTE_IT_FFMPEG_DIR"); dir != "" {
		t.Setenv("OPENREMOTE_FFMPEG_DIR", dir)
	}
	t.Setenv("LD_LIBRARY_PATH", "/usr/lib:"+os.Getenv("LD_LIBRARY_PATH"))
	t.Cleanup(func() {
		if bin, err := exec.LookPath("wl-copy"); err == nil {
			cmd := exec.Command(bin)
			cmd.Stdin = nil
			_ = cmd.Run()
		}
	})

	ctx, cancel := context.WithTimeout(context.Background(), 150*time.Second)
	defer cancel()
	server := httptest.NewServer(signal.NewServer(signal.ServerConfig{MaxSession: 2 * time.Minute}))
	defer server.Close()

	// GUI agent pipes: ui (test -> agent) and out (agent -> test events).
	uiR, uiW := io.Pipe()
	defer uiW.Close()
	outR, outW := io.Pipe()
	defer outR.Close()
	defer outW.Close()

	cfg := agent.Config{
		Origin:          server.URL,
		IncludeLoopback: true,
		LoopbackOnly:    true,
		PrepareVideo:    true,
		Codecs:          []string{hostio.CodecH264},
		Minimal:         true,
		Voice:           true,
	}
	go func() {
		_ = RunGUIAgent(ctx, cfg, uiR, outW, ExecWorkerLauncher(workerPath))
	}()
	hostEvents := make(chan agent.Event, 512)
	go func() {
		s := bufio.NewScanner(outR)
		s.Buffer(make([]byte, 16384), 2<<20)
		for s.Scan() {
			var e agent.Event
			if json.Unmarshal(s.Bytes(), &e) == nil {
				hostEvents <- e
			}
		}
	}()
	nextHost := func(kind string) agent.Event {
		t.Helper()
		deadline := time.After(60 * time.Second)
		for {
			select {
			case e := <-hostEvents:
				if e.Kind == kind {
					return e
				}
			case <-deadline:
				t.Fatalf("host waiting for %s timed out", kind)
			case <-ctx.Done():
				t.Fatalf("host waiting for %s: %v", kind, ctx.Err())
			}
		}
	}

	viR, viW := io.Pipe()
	defer viW.Close()
	voR, voW := io.Pipe()
	defer voR.Close()
	defer voW.Close()
	go func() {
		defer voW.Close()
		_ = viewer.RunLoopback(ctx, server.URL, viR, voW)
	}()
	viewerEvents := make(chan viewer.Event, 512)
	go func() {
		for {
			f, err := hostio.Read(voR)
			if err != nil {
				return
			}
			if f.Kind == hostio.Command {
				var e viewer.Event
				if json.Unmarshal(f.Data, &e) == nil {
					viewerEvents <- e
				}
			}
		}
	}()
	nextViewer := func(kinds ...string) viewer.Event {
		t.Helper()
		deadline := time.After(45 * time.Second)
		for {
			select {
			case e := <-viewerEvents:
				for _, k := range kinds {
					if e.Kind == k {
						return e
					}
				}
			case <-deadline:
				t.Fatalf("viewer waiting for one of %v timed out", kinds)
			case <-ctx.Done():
				t.Fatalf("viewer waiting for %v: %v", kinds, ctx.Err())
			}
		}
	}
	sendViewer := func(line string) {
		t.Helper()
		if _, err := io.WriteString(viW, line+"\n"); err != nil {
			t.Fatalf("viewer stdin: %v", err)
		}
	}

	code := nextHost("ready").Code
	if code == "" {
		t.Fatal("host ready without a pairing code")
	}
	sendViewer(`{"kind":"connect","code":"` + code + `","mode":"control","profile":"balanced","clipboard":true}`)
	nextHost("request")

	// Deliberately request every stripped capability. The GUI agent's
	// Minimal sanitizer must remove them before the agent sees the
	// approval; the nonexistent file directory would fail the session if
	// the agent tried to open a file receiver.
	approval := hostio.Approval{
		Mode:          "control",
		Clipboard:     true,
		Microphone:    true,
		Gamepad:       true,
		FileDirectory: "/tmp/or-it-nonexistent-files-dir",
	}
	raw, _ := json.Marshal(approval)
	if err := hostio.Write(uiW, hostio.Frame{Kind: hostio.Command, Data: raw}); err != nil {
		t.Fatal(err)
	}
	nextHost("connected")
	nextViewer("quality-ready")
	t.Log("session connected, quality-ready received")

	// Video frames must actually flow host -> viewer.
	stats := nextViewer("frame-stats")
	f64 := func(p *float64) float64 {
		if p == nil {
			return 0
		}
		return *p
	}
	t.Logf("frame-stats: capture=%.1fms encode=%.1fms presentFPS=%.2f encoder=%s/%s",
		f64(stats.CaptureMs), stats.EncodeMs, f64(stats.PresentFPS), stats.Encoder, stats.EncoderBackend)

	// Input: move to centre and release; session must survive it.
	sendViewer(`{"kind":"input","input":{"kind":"motion","x":0.5,"y":0.5}}`)
	sendViewer(`{"kind":"input","input":{"kind":"release"}}`)
	// Click down/up at centre exercises the button path too.
	sendViewer(`{"kind":"input","input":{"kind":"click","x":0.5,"y":0.5,"button":0,"down":true}}`)
	sendViewer(`{"kind":"input","input":{"kind":"click","x":0.5,"y":0.5,"button":0,"down":false}}`)

	// Clipboard sync (v1 text): write from viewer, read back from host.
	sendViewer(`{"kind":"clipboard","clip":{"action":"write","text":"minimal-it-text"}}`)
	written := nextViewer("clipboard")
	if written.Clip == nil || written.Clip.Action != "written" {
		t.Fatalf("clipboard write not acknowledged: %+v", written.Clip)
	}
	time.Sleep(500 * time.Millisecond)
	sendViewer(`{"kind":"clipboard","clip":{"action":"read"}}`)
	read := nextViewer("clipboard")
	if read.Clip == nil || read.Clip.Text != "minimal-it-text" {
		t.Fatalf("clipboard read mismatch: %+v", read.Clip)
	}
	t.Log("clipboard roundtrip OK")

	// Voice (viewer -> host) is the one interactive capability Minimal
	// keeps: the microphone approval is repurposed as voice playback to
	// the host speakers, so start must succeed and packets must flow
	// without disturbing the session.
	sendViewer(`{"kind":"microphone-start","epoch":7}`)
	if e := nextViewer("microphone-ready"); e.Epoch != 7 {
		t.Fatalf("microphone-start not ready (epoch %d)", e.Epoch)
	}
	// One dummy Opus packet (the worker's decoder drops undecodable data
	// silently; liveness is what matters here).
	sendViewer(`{"kind":"microphone-packet","epoch":7,"packet":"AAAAAAAAAAAAAAAAAAAAAA=="}`)
	time.Sleep(300 * time.Millisecond)
	sendViewer(`{"kind":"microphone-stop","epoch":7}`)
	time.Sleep(200 * time.Millisecond)
	t.Log("voice viewer->host start/packet/stop OK")

	// Stripped capabilities must be unavailable to a real viewer.
	sendViewer(`{"kind":"gamepad-connect","epoch":9,"padType":"standard"}`)
	if e := nextViewer("gamepad-error"); e.Error == "" {
		t.Fatal("gamepad-connect unexpectedly succeeded under Minimal")
	}
	sendViewer(`{"kind":"unlock-request","unlock":{"id":"u1","action":"state"}}`)
	if e := nextViewer("unlock-result"); e.Unlock == nil || e.Unlock.Status != "unavailable" {
		t.Fatalf("unlock not rejected as unavailable: %+v", e.Unlock)
	}
	sendViewer(`{"kind":"launch-app","id":"l1","appId":"org.example.App"}`)
	if e := nextViewer("launch-result"); e.OK {
		t.Fatal("launch-app unexpectedly succeeded under Minimal")
	}
	// File sending needs the file channel, which Minimal never opens:
	// no file reply of any kind may arrive.
	sendViewer(`{"kind":"file","path":"/etc/hostname"}`)
	noFile := time.After(1500 * time.Millisecond)
loop:
	for {
		select {
		case e := <-viewerEvents:
			if e.Kind == "file" || e.Kind == "clipboard-v2" {
				t.Fatalf("unexpected file activity under Minimal: %s", e.Kind)
			}
		case <-noFile:
			break loop
		case <-ctx.Done():
			t.Fatalf("waiting out file rejection: %v", ctx.Err())
		}
	}
	t.Log("minimal profile rejections OK; session still alive after input:", ctx.Err() == nil)
}
