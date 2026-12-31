// SPDX-License-Identifier: GPL-3.0-only
// OpenRemote original portions only. Copyright (c) 2026 pepedd864.
// See LICENSE and NOTICE (GPLv3 section 7(b) attribution). No warranty.
// Third-party materials retain their own licenses. See THIRD_PARTY.md.

package linuxhost

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"sync"
	"sync/atomic"

	"github.com/pepedd864/open-remote/internal/agent"
	"github.com/pepedd864/open-remote/internal/hostio"
)

type activeWorker struct {
	proc   WorkerProcess
	cancel context.CancelFunc
	done   chan struct{}
	// stopping marks an intended exit. Any other one is a crash.
	stopping atomic.Bool
}

// workerSlot tracks the live worker for the UI forwarder goroutine: it
// forwards voice-config commands straight to the worker (bypassing the
// agent, which has no session to route them to outside a call) and keeps
// the latest config so a freshly started worker receives it immediately.
type workerSlot struct {
	mu      sync.Mutex
	current *activeWorker
	pending []byte
}

func (s *workerSlot) publish(data []byte) {
	if s == nil {
		return
	}
	cp := append([]byte(nil), data...)
	s.mu.Lock()
	s.pending = cp
	cur := s.current
	s.mu.Unlock()
	if cur != nil {
		_ = cur.proc.SendLine(cp)
	}
}

func (s *workerSlot) setCurrent(w *activeWorker) {
	if s == nil {
		return
	}
	s.mu.Lock()
	s.current = w
	pending := s.pending
	s.mu.Unlock()
	if pending != nil {
		_ = w.proc.SendLine(pending)
	}
}

func (s *workerSlot) clearCurrent(w *activeWorker) {
	if s == nil {
		return
	}
	s.mu.Lock()
	if s.current == w {
		s.current = nil
	}
	s.mu.Unlock()
}

// lockedLineWriter serializes writes to the UI stdout shared by the
// event dispatcher and worker reply peeking.
type lockedLineWriter struct {
	mu sync.Mutex
	w  io.Writer
}

func (l *lockedLineWriter) Write(p []byte) (int, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.w.Write(p)
}

func startWorker(ctx context.Context, launchWorker WorkerLauncher, writer *lockedFrameWriter, onVoiceReply func(data []byte)) (*activeWorker, error) {
	wctx, wcancel := context.WithCancel(ctx)
	proc, err := launchWorker(wctx)
	if err != nil {
		wcancel()
		return nil, err
	}
	done := make(chan struct{})
	current := &activeWorker{proc: proc, cancel: wcancel, done: done}
	go func(p WorkerProcess, d chan struct{}, active *activeWorker) {
		defer close(d)
		for {
			frame, err := p.ReadFrame()
			if err != nil {
				if !active.stopping.Load() {
					fmt.Fprintf(os.Stderr, "openremote gui: worker read ended: %v\n", err)
					_ = writer.writeCommand(map[string]string{"kind": "end-session", "error": "The desktop capture process stopped"})
				} else {
					fmt.Fprintf(os.Stderr, "openremote gui: worker stopped intentionally\n")
				}
				return
			}
			// Voice settings replies are consumed here: they belong to the
			// local UI, not to a peer session, and outside a session the
			// agent's event channel has no consumer.
			if onVoiceReply != nil && frame.Kind == hostio.Command {
				var probe struct {
					Kind string `json:"kind"`
				}
				if json.Unmarshal(frame.Data, &probe) == nil &&
					(probe.Kind == "voice-config-applied" || probe.Kind == "voice-config-error") {
					onVoiceReply(frame.Data)
					continue
				}
			}
			if err := writer.writeFrame(frame); err != nil {
				return
			}
		}
	}(proc, done, current)

	return current, nil
}

// RunGUIAgent leaves registration, approval and session cleanup in the UI.
// The trusted agent emits prepare-video only after validating the local grant.
// Media and input move directly between native processes.
func RunGUIAgent(parent context.Context, cfg agent.Config, ui io.ReadCloser, out io.Writer, launch WorkerLauncher) error {
	// The worker pre-authorizes the portal at host start when this is set, so
	// the compositor's RemoteDesktop consent dialog happens when the user
	// enables hosting instead of during the first phone connection.
	_ = os.Setenv("OPENREMOTE_PORTAL_WARM", "1")
	ctx, cancel := context.WithCancel(parent)
	defer cancel()
	inR, inW := io.Pipe()
	eventsR, eventsW := io.Pipe()
	writer := &lockedFrameWriter{w: inW}
	defer ui.Close()
	defer eventsR.Close()
	defer inW.Close()
	done := make(chan error, 1)
	go func() {
		err := agent.Run(ctx, cfg, inR, eventsW)
		eventsW.Close()
		done <- err
	}()
	slot := &workerSlot{}
	lout := &lockedLineWriter{w: out}
	go func() {
		defer cancel()
		defer inW.Close()
		for {
			f, err := hostio.Read(ui)
			if err != nil {
				fmt.Fprintf(os.Stderr, "openremote gui: ui closed: %v\n", err)
				return
			}
			if f.Kind != hostio.Command {
				// The Flutter host also launches a legacy worker and relays its
				// media frames (video/audio/clipboard/...) onto the helper's
				// stdin. The helper now owns a worker, so ignore those relayed
				// frames instead of treating them as a protocol error and
				// cancelling the session.
				continue
			}
			// Voice/audio settings go straight to the worker (and are
			// remembered for the next worker start); the agent never sees
			// them. See workerSlot.
			var cmdProbe struct {
				Kind string `json:"kind"`
			}
			if json.Unmarshal(f.Data, &cmdProbe) == nil && cmdProbe.Kind == "voice-config" {
				slot.publish(f.Data)
				continue
			}
			// The Linux worker ships a virtual gamepad backend. The UI's
			// approval does not carry that platform detail, so enable the
			// gamepad capability here whenever a real control/view grant is
			// made; the agent then binds the gamepad channels and the worker
			// creates the pad when the controller connects.
			var approval hostio.Approval
			if json.Unmarshal(f.Data, &approval) == nil &&
				(approval.Mode == "control" || approval.Mode == "view") {
				if cfg.Minimal {
					// Minimal profile: strip gamepad/file-receive capabilities
					// before the agent sees the approval. The microphone
					// approval is kept only as the viewer->host voice-call
					// direction (the Linux worker plays it to the physical
					// speakers; no virtual mic is ever exposed).
					approval.Gamepad = false
					approval.Microphone = cfg.Voice
					approval.FileDirectory = ""
				} else {
					approval.Gamepad = true
				}
				if data, err := json.Marshal(approval); err == nil {
					f.Data = data
				}
			}
			if err := writer.writeFrame(f); err != nil {
				fmt.Fprintf(os.Stderr, "openremote gui: forward ui command failed: %v\n", err)
				return
			}
		}
	}()
	if err := dispatchGUI(ctx, eventsR, lout, writer, launch, slot); err != nil {
		return err
	}
	return <-done
}

func dispatchGUI(ctx context.Context, events io.Reader, out io.Writer, writer *lockedFrameWriter, launch WorkerLauncher, slot *workerSlot) error {
	var current *activeWorker
	stop := func() {
		if current == nil {
			return
		}
		slot.clearCurrent(current)
		fmt.Fprintf(os.Stderr, "openremote gui: stopping worker\n")
		current.stopping.Store(true)
		current.proc.Stop()
		current.cancel()
		<-current.done
		current = nil
	}
	defer stop()
	scan := bufio.NewScanner(events)
	scan.Buffer(make([]byte, 16384), 2<<20)
	for scan.Scan() {
		raw := scan.Bytes()
		var ev struct {
			Kind string `json:"kind"`
		}
		if err := json.Unmarshal(raw, &ev); err != nil {
			return err
		}
		ui, native := true, false
		switch ev.Kind {
		case "session-ended":
			// Keep the worker alive after a phone session ends. The portal
			// RemoteDesktop session cannot be persisted; keeping the worker
			// (and its portal session + prewarm) lets the next phone connection
			// reuse it without another KDE consent dialog. The worker's
			// end-session still stops media/input via the native event below.
		case "request", "ready", "offline", "heartbeat", "error":
		case "connected", "recovered", "recovering":
			native = true
		default:
			ui, native = false, true
		}
		if ev.Kind == "ready" && current == nil {
			var err error
			current, err = startWorker(ctx, launch, writer, func(data []byte) {
				_, _ = out.Write(append(append([]byte(nil), data...), 10))
			})
			if err == nil {
				slot.setCurrent(current)
			}
			if err != nil {
				if err = writer.writeCommand(map[string]string{"kind": "end-session", "error": "Cannot launch desktop capture"}); err != nil {
					return err
				}
				continue
			}
		}
		if ev.Kind == "prepare-video" && current == nil {
			var err error
			current, err = startWorker(ctx, launch, writer, func(data []byte) {
				_, _ = out.Write(append(append([]byte(nil), data...), 10))
			})
			if err == nil {
				slot.setCurrent(current)
			}
			if err != nil {
				if err = writer.writeCommand(map[string]string{"kind": "end-session", "error": "Cannot launch desktop capture"}); err != nil {
					return err
				}
				continue
			}
		}
		if native && current != nil {
			if err := current.proc.SendLine(raw); err != nil {
				stop()
				if err = writer.writeCommand(map[string]string{"kind": "end-session", "error": "Desktop capture stopped"}); err != nil {
					return err
				}
			}
		}
		if ui {
			if _, err := out.Write(append(append([]byte(nil), raw...), 10)); err != nil {
				return err
			}
		}
	}
	if err := scan.Err(); err != nil {
		fmt.Fprintf(os.Stderr, "openremote gui: agent event scan failed: %v\n", err)
		return err
	}
	fmt.Fprintf(os.Stderr, "openremote gui: agent events ended\n")
	return nil
}
