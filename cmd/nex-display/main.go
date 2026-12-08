package main

import (
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"net"
	"os"
	"runtime"
	"strings"
	"sync"
	"time"

	"github.com/nex-harness/nex-display/internal/backend"
	"github.com/nex-harness/nex-display/internal/encoder"
	"github.com/nex-harness/nex-display/internal/ipc"
)

const version = "0.1.0"

func main() {
	probeFlag := flag.Bool("probe", false, "Print hardware/display capabilities as JSON and exit")
	ipcSocket := flag.String("ipc-socket", "", "Connect to runner-owned Unix Domain Socket path")
	ipcTCP := flag.String("ipc-tcp", "", "Connect to runner-owned loopback TCP address (e.g. 127.0.0.1:49200)")
	listenSocket := flag.String("listen", "", "Listen as standalone daemon on Unix Domain Socket path")
	flag.Parse()

	b := backend.New()
	ffmpegBin, cands := encoder.ProbeFFmpeg()

	if *probeFlag {
		printProbeJSON(b, cands)
		return
	}

	if *ipcSocket != "" {
		conn, err := net.Dial("unix", *ipcSocket)
		if err != nil {
			fmt.Fprintf(os.Stderr, "nex-display: dial unix %s: %v\n", *ipcSocket, err)
			os.Exit(1)
		}
		serveConn(conn, b, ffmpegBin, cands)
		return
	}

	if *ipcTCP != "" {
		conn, err := net.Dial("tcp", *ipcTCP)
		if err != nil {
			fmt.Fprintf(os.Stderr, "nex-display: dial tcp %s: %v\n", *ipcTCP, err)
			os.Exit(1)
		}
		serveConn(conn, b, ffmpegBin, cands)
		return
	}

	if *listenSocket != "" {
		_ = os.Remove(*listenSocket)
		ln, err := net.Listen("unix", *listenSocket)
		if err != nil {
			fmt.Fprintf(os.Stderr, "nex-display: listen %s: %v\n", *listenSocket, err)
			os.Exit(1)
		}
		_ = os.Chmod(*listenSocket, 0o600)
		defer ln.Close()
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			go serveConn(conn, b, ffmpegBin, cands)
		}
	}

	flag.Usage()
	os.Exit(2)
}

func printProbeJSON(b backend.Backend, cands []encoder.Candidate) {
	canCap, canIn := b.Permissions()
	hasHW := false
	for _, c := range cands {
		if c.Hardware {
			hasHW = true
			break
		}
	}
	probe := map[string]any{
		"version":  version,
		"platform": runtime.GOOS,
		"arch":     runtime.GOARCH,
		"backend":  b.Name(),
		"has_gpu":  b.HasGPU() && hasHW,
		"codecs":   encoder.CapabilitiesFromCandidates(cands),
		"displays": b.Displays(),
		"permissions": map[string]bool{
			"screen_capture":   canCap,
			"input_injection":  canIn,
			"screen_recording": canCap,
			"accessibility":    canIn,
		},
	}
	out, _ := json.MarshalIndent(probe, "", "  ")
	fmt.Println(string(out))
}

type sessionRunner struct {
	conn      net.Conn
	writeMu   sync.Mutex
	b         backend.Backend
	ffmpegBin string
	cands     []encoder.Candidate

	mu          sync.Mutex
	displayID   string
	codec       string
	tier        string
	width       int
	height      int
	fps         int
	bitrateBps  uint32
	paused      bool
	initialized bool
	enc         *encoder.PipeEncoder
	loopStop    chan struct{}
}

func serveConn(conn net.Conn, b backend.Backend, ffmpegBin string, cands []encoder.Candidate) {
	defer conn.Close()
	sr := &sessionRunner{
		conn:       conn,
		b:          b,
		ffmpegBin:  ffmpegBin,
		cands:      cands,
		fps:        30,
		bitrateBps: 4_000_000,
		paused:     true,
	}
	defer sr.stopCaptureLoop()

	for {
		frame, err := ipc.ReadFrame(conn)
		if err != nil {
			return
		}
		sr.handleFrame(frame)
	}
}

func (s *sessionRunner) sendFrame(msgType byte, flags uint16, payload []byte) {
	s.writeMu.Lock()
	defer s.writeMu.Unlock()
	_ = ipc.WriteFrame(s.conn, msgType, flags, payload)
}

func (s *sessionRunner) sendJSON(msgType byte, obj any) {
	s.writeMu.Lock()
	defer s.writeMu.Unlock()
	_ = ipc.WriteJSON(s.conn, msgType, 0, obj)
}

func (s *sessionRunner) handleFrame(f ipc.Frame) {
	switch f.Type {
	case ipc.MsgInit:
		var p ipc.InitParams
		_ = json.Unmarshal(f.Payload, &p)

		s.mu.Lock()
		if p.DisplayID != "" {
			s.displayID = p.DisplayID
		}
		if p.Codec != "" {
			s.codec = p.Codec
		}
		if p.CodecTier != "" {
			s.tier = p.CodecTier
		}
		s.width = p.Width
		s.height = p.Height
		if p.MaxFPS > 0 {
			s.fps = p.MaxFPS
		}
		if p.BitrateBps > 0 {
			s.bitrateBps = p.BitrateBps
		}
		wasInit := s.initialized
		wasPaused := s.paused
		s.initialized = true
		s.mu.Unlock()

		displays := s.b.Displays()
		activeDisp := displays[0]
		for _, d := range displays {
			if (p.DisplayID != "" && d.ID == p.DisplayID) || (p.DisplayID == "" && d.Primary) {
				activeDisp = d
				break
			}
		}
		canCap, canIn := s.b.Permissions()
		selected := encoder.SelectCandidate(s.cands, s.codec, s.tier)
		codecName := ""
		codecTier := "software"
		encName := ""
		hasGPU := false
		if selected != nil {
			codecName = selected.Codec
			encName = selected.FFmpeg
			if selected.Hardware {
				codecTier = "hardware"
				hasGPU = true
			}
		}

		s.sendJSON(ipc.MsgReady, map[string]any{
			"version":        version,
			"backend":        s.b.Name(),
			"has_gpu":        hasGPU,
			"codec":          codecName,
			"codec_tier":     codecTier,
			"encoder_name":   encName,
			"logical_width":  activeDisp.Width,
			"logical_height": activeDisp.Height,
			"scale_factor":   activeDisp.ScaleFactor,
			"codecs":         encoder.CapabilitiesFromCandidates(s.cands),
			"displays":       displays,
			"permissions": map[string]bool{
				"screen_capture":   canCap,
				"input_injection":  canIn,
				"screen_recording": canCap,
				"accessibility":    canIn,
			},
		})

		if wasInit && !wasPaused {
			s.restartCaptureLoop()
		}

	case ipc.MsgPauseStream:
		paused := len(f.Payload) > 0 && f.Payload[0] != 0
		s.mu.Lock()
		s.paused = paused
		s.mu.Unlock()
		if paused {
			s.stopCaptureLoop()
		} else {
			s.restartCaptureLoop()
		}

	case ipc.MsgStop:
		s.mu.Lock()
		s.paused = true
		s.mu.Unlock()
		s.stopCaptureLoop()

	case ipc.MsgForceIDR:
		s.mu.Lock()
		enc := s.enc
		s.mu.Unlock()
		if enc != nil {
			_ = enc.ForceIDR()
		}

	case ipc.MsgSetBitrate:
		if len(f.Payload) >= 4 {
			bps := binary.LittleEndian.Uint32(f.Payload[0:4])
			s.mu.Lock()
			s.bitrateBps = bps
			paused := s.paused
			s.mu.Unlock()
			if !paused {
				s.restartCaptureLoop()
			}
		}

	case ipc.MsgSetFPS:
		if len(f.Payload) >= 2 {
			fps := int(binary.LittleEndian.Uint16(f.Payload[0:2]))
			if fps > 0 && fps <= 60 {
				s.mu.Lock()
				s.fps = fps
				paused := s.paused
				s.mu.Unlock()
				if !paused {
					s.restartCaptureLoop()
				}
			}
		}

	case ipc.MsgResize:
		var r struct {
			Width  int `json:"width"`
			Height int `json:"height"`
		}
		if json.Unmarshal(f.Payload, &r) == nil && r.Width > 0 && r.Height > 0 {
			s.mu.Lock()
			s.width = r.Width
			s.height = r.Height
			paused := s.paused
			s.mu.Unlock()
			if !paused {
				s.restartCaptureLoop()
			}
		}

	case ipc.MsgInputMouse:
		if pkt, err := ipc.DecodeMousePacket(f.Payload); err == nil {
			s.mu.Lock()
			did := s.displayID
			s.mu.Unlock()
			_ = s.b.InjectMouse(pkt, did)
		}

	case ipc.MsgInputKey:
		var kp ipc.KeyPacket
		if json.Unmarshal(f.Payload, &kp) == nil {
			_ = s.b.InjectKey(kp)
		}

	case ipc.MsgInputText:
		if len(f.Payload) > 0 {
			_ = s.b.InjectText(string(f.Payload))
		}

	case ipc.MsgClipboardSet:
		_ = s.b.SetClipboard(string(f.Payload))

	case ipc.MsgSnapshotReq:
		var req struct {
			ReqID     uint32 `json:"req_id"`
			MaxWidth  int    `json:"max_width"`
			MaxHeight int    `json:"max_height"`
		}
		_ = json.Unmarshal(f.Payload, &req)
		s.mu.Lock()
		did := s.displayID
		s.mu.Unlock()
		img, disp, err := s.b.CaptureRGBA(did, 0, 0)
		if err != nil {
			s.sendJSON(ipc.MsgError, map[string]any{
				"code":    "capture_failed",
				"message": err.Error(),
				"fatal":   false,
			})
			return
		}
		pngBytes, iw, ih, err := backend.EncodePNG(img, req.MaxWidth, req.MaxHeight)
		if err != nil {
			s.sendJSON(ipc.MsgError, map[string]any{
				"code":    "encode_failed",
				"message": err.Error(),
				"fatal":   false,
			})
			return
		}
		payload := ipc.EncodeSnapshotResp(req.ReqID, disp.Width, disp.Height, iw, ih, float32(disp.ScaleFactor), pngBytes)
		s.sendFrame(ipc.MsgSnapshotResp, 0, payload)

	case ipc.MsgPing:
		s.sendFrame(ipc.MsgPong, 0, f.Payload)
	}
}

func (s *sessionRunner) stopCaptureLoop() {
	s.mu.Lock()
	stop := s.loopStop
	s.loopStop = nil
	enc := s.enc
	s.enc = nil
	s.mu.Unlock()

	if stop != nil {
		close(stop)
	}
	if enc != nil {
		enc.Close()
	}
}

func (s *sessionRunner) restartCaptureLoop() {
	s.stopCaptureLoop()

	s.mu.Lock()
	displayID := s.displayID
	codec := s.codec
	tier := s.tier
	reqW := s.width
	reqH := s.height
	fps := s.fps
	bitrate := s.bitrateBps
	s.mu.Unlock()

	if s.ffmpegBin == "" || len(s.cands) == 0 {
		return
	}
	cand := encoder.SelectCandidate(s.cands, codec, tier)
	if cand == nil {
		return
	}

	displays := s.b.Displays()
	activeDisp := displays[0]
	for _, d := range displays {
		if (displayID != "" && d.ID == displayID) || (displayID == "" && d.Primary) {
			activeDisp = d
			break
		}
	}
	w, h := activeDisp.Width, activeDisp.Height
	if reqW > 0 && reqH > 0 {
		w, h = reqW, reqH
	}
	w = max(64, (w/2)*2)
	h = max(64, (h/2)*2)

	enc, err := encoder.NewPipeEncoder(s.ffmpegBin, *cand, w, h, fps, bitrate, func(au ipc.VideoAU) {
		flags, payload := ipc.EncodeVideoAU(au)
		s.sendFrame(ipc.MsgVideoAU, flags, payload)
	})
	if err != nil {
		// If hardware encoder failed to initialize (e.g. driver error), fall back to software x264.
		if cand.Hardware {
			sw := encoder.SelectCandidate(s.cands, strings.TrimSpace(codec), "software")
			if sw != nil {
				enc, err = encoder.NewPipeEncoder(s.ffmpegBin, *sw, w, h, fps, bitrate, func(au ipc.VideoAU) {
					flags, payload := ipc.EncodeVideoAU(au)
					s.sendFrame(ipc.MsgVideoAU, flags, payload)
				})
			}
		}
		if err != nil {
			s.sendJSON(ipc.MsgError, map[string]any{
				"code":    "encoder_init_failed",
				"message": err.Error(),
				"fatal":   false,
			})
			return
		}
	}

	stopCh := make(chan struct{})
	s.mu.Lock()
	s.enc = enc
	s.loopStop = stopCh
	s.mu.Unlock()

	go func() {
		interval := time.Second / time.Duration(max(1, fps))
		ticker := time.NewTicker(interval)
		defer ticker.Stop()
		for {
			select {
			case <-stopCh:
				return
			case <-ticker.C:
				img, _, err := s.b.CaptureRGBA(displayID, enc.Width(), enc.Height())
				if err != nil || img == nil {
					continue
				}
				_ = enc.WriteRGBA(img.Pix)
			}
		}
	}()
}
