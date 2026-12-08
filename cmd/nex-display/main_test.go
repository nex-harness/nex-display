package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"image/png"
	"net"
	"testing"
	"time"

	"github.com/nex-harness/nex-display/internal/backend"
	"github.com/nex-harness/nex-display/internal/encoder"
	"github.com/nex-harness/nex-display/internal/ipc"
)

func TestServeConnInitSnapshotAndVideoStream(t *testing.T) {
	c1, c2 := net.Pipe()
	defer c1.Close()
	defer c2.Close()

	b := backend.New()
	ffmpegBin, cands := encoder.ProbeFFmpeg()

	go serveConn(c2, b, ffmpegBin, cands)

	// 1. Send INIT and expect READY
	if err := ipc.WriteJSON(c1, ipc.MsgInit, 0, ipc.InitParams{
		TargetKind: "desktop",
		Codec:      "h264",
		MaxFPS:     15,
		BitrateBps: 1_500_000,
	}); err != nil {
		t.Fatalf("write init: %v", err)
	}
	f, err := ipc.ReadFrame(c1)
	if err != nil {
		t.Fatalf("read ready: %v", err)
	}
	if f.Type != ipc.MsgReady {
		t.Fatalf("expected READY (0x81), got 0x%02x", f.Type)
	}
	var ready map[string]any
	if err := json.Unmarshal(f.Payload, &ready); err != nil {
		t.Fatalf("parse ready: %v", err)
	}
	if ready["version"] != version {
		t.Fatalf("unexpected ready payload: %+v", ready)
	}

	// 2. Request PNG snapshot
	if err := ipc.WriteJSON(c1, ipc.MsgSnapshotReq, 0, map[string]any{"req_id": 7, "max_width": 640}); err != nil {
		t.Fatalf("write snapshot req: %v", err)
	}
	sf, err := ipc.ReadFrame(c1)
	if err != nil {
		t.Fatalf("read snapshot resp: %v", err)
	}
	if sf.Type != ipc.MsgSnapshotResp || len(sf.Payload) < 16 {
		t.Fatalf("expected SNAPSHOT_RESP (0xA0), got 0x%02x len=%d", sf.Type, len(sf.Payload))
	}
	reqID := binary.LittleEndian.Uint32(sf.Payload[0:4])
	if reqID != 7 {
		t.Fatalf("expected req_id=7, got %d", reqID)
	}
	img, err := png.Decode(bytes.NewReader(sf.Payload[16:]))
	if err != nil {
		t.Fatalf("decode snapshot PNG: %v", err)
	}
	if img.Bounds().Dx() != 640 {
		t.Fatalf("expected downscaled width 640, got %d", img.Bounds().Dx())
	}

	// 3. If ffmpeg is available locally, verify live H.264 VIDEO_AU emission when unpaused
	if ffmpegBin != "" && len(cands) > 0 {
		if err := ipc.WriteFrame(c1, ipc.MsgPauseStream, 0, []byte{0}); err != nil {
			t.Fatalf("unpause: %v", err)
		}
		_ = c1.SetReadDeadline(time.Now().Add(5 * time.Second))
		vf, err := ipc.ReadFrame(c1)
		if err != nil {
			t.Fatalf("expected VIDEO_AU frame: %v", err)
		}
		if vf.Type != ipc.MsgVideoAU || len(vf.Payload) <= 16 {
			t.Fatalf("unexpected video frame type=0x%02x len=%d", vf.Type, len(vf.Payload))
		}
		if (vf.Flags & ipc.VideoFlagIDR) == 0 {
			t.Fatalf("expected first emitted VIDEO_AU to carry IDR flag, flags=0x%04x", vf.Flags)
		}
		_ = ipc.WriteFrame(c1, ipc.MsgPauseStream, 0, []byte{1})
	}
}
