package ipc

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
)

// Canonical binary IPC framing strictly matching protocol/nex_display_ipc.h (Protocol v1).
const (
	Version       byte   = 0x01
	HeaderLen            = 8
	MaxPayloadLen uint32 = 32 * 1024 * 1024
)

// Runner -> Adaptor opcodes (0x01 - 0x3F).
const (
	MsgInit         byte = 0x01 // JSON
	MsgStop         byte = 0x02 // empty
	MsgResize       byte = 0x03 // JSON
	MsgSetBitrate   byte = 0x04 // u32 LE bps
	MsgForceIDR     byte = 0x05 // empty
	MsgSetFPS       byte = 0x06 // u16 LE fps
	MsgPauseStream  byte = 0x07 // u8 paused (0/1)
	MsgInputMouse   byte = 0x10 // 20B packed LE struct nex_ipc_mouse_event
	MsgInputKey     byte = 0x11 // JSON
	MsgInputText    byte = 0x12 // UTF-8 bytes
	MsgClipboardSet byte = 0x13 // UTF-8 bytes
	MsgSnapshotReq  byte = 0x20 // JSON
	MsgPing         byte = 0x30 // u64 LE ts_ns
)

// Adaptor -> Runner opcodes (0x81 - 0xBF).
const (
	MsgReady            byte = 0x81 // JSON
	MsgError            byte = 0x82 // JSON
	MsgGeometryChanged  byte = 0x83 // JSON
	MsgVideoAU          byte = 0x90 // 16B LE prefix + raw Annex-B/OBU
	MsgCursorShape      byte = 0x91 // JSON
	MsgClipboardChanged byte = 0x92 // UTF-8 bytes
	MsgSnapshotResp     byte = 0xA0 // 16B LE prefix + PNG bytes
	MsgPong             byte = 0xB0 // u64 LE ts_ns
)

// VIDEO_AU flags bitmask.
const (
	VideoCodecMask uint16 = 0x0007
	VideoCodecH264 uint16 = 0x0001
	VideoCodecH265 uint16 = 0x0002
	VideoCodecAV1  uint16 = 0x0003
	VideoFlagIDR   uint16 = 0x0008
	VideoFlagHW    uint16 = 0x0010
)

// Mouse event types & buttons.
const (
	MouseMove  byte = 1
	MouseDown  byte = 2
	MouseUp    byte = 3
	MouseWheel byte = 4

	MouseBtnNone    byte = 0
	MouseBtnLeft    byte = 1
	MouseBtnMiddle  byte = 2
	MouseBtnRight   byte = 3
	MouseBtnBack    byte = 4
	MouseBtnForward byte = 5
)

// Modifier bitmask.
const (
	ModShift uint16 = 1 << 0
	ModCtrl  uint16 = 1 << 1
	ModAlt   uint16 = 1 << 2
	ModMeta  uint16 = 1 << 3
)

type Frame struct {
	Version byte
	Type    byte
	Flags   uint16
	Payload []byte
}

type MousePacket struct {
	EventType byte
	Button    byte
	Modifiers uint16
	XNorm     float32
	YNorm     float32
	DeltaX    float32
	DeltaY    float32
}

type KeyPacket struct {
	Code      string `json:"code"`
	Key       string `json:"key"`
	Modifiers uint16 `json:"modifiers"`
	Down      bool   `json:"down"`
}

type InitParams struct {
	TargetKind        string  `json:"target_kind"`
	DisplayID         string  `json:"display_id,omitempty"`
	WindowID          uint64  `json:"window_id,omitempty"`
	Width             int     `json:"width,omitempty"`
	Height            int     `json:"height,omitempty"`
	DPR               float64 `json:"dpr,omitempty"`
	Codec             string  `json:"codec,omitempty"`
	CodecTier         string  `json:"codec_tier,omitempty"`
	MaxFPS            int     `json:"max_fps,omitempty"`
	BitrateBps        uint32  `json:"bitrate_bps,omitempty"`
	WaylandSocketName string  `json:"wayland_socket_name,omitempty"`
	EnableGPU         bool    `json:"enable_gpu"`
}

type DisplayInfo struct {
	ID          string  `json:"id"`
	Name        string  `json:"name"`
	X           int     `json:"x"`
	Y           int     `json:"y"`
	Width       int     `json:"width"`
	Height      int     `json:"height"`
	ScaleFactor float64 `json:"scale_factor"`
	Primary     bool    `json:"primary"`
}

type CodecCapability struct {
	Codec    string `json:"codec"`
	Hardware bool   `json:"hardware"`
	Software bool   `json:"software"`
	HWDriver string `json:"hw_driver,omitempty"`
	Accel    string `json:"accel"`
	Encoder  string `json:"encoder"`
	Priority int    `json:"priority"`
}

type VideoAU struct {
	Codec      string
	Keyframe   bool
	Hardware   bool
	PTSUs      uint64
	DurationUs uint32
	Width      uint16
	Height     uint16
	Data       []byte
}

func WriteFrame(w io.Writer, msgType byte, flags uint16, payload []byte) error {
	if uint32(len(payload)) > MaxPayloadLen {
		return fmt.Errorf("ipc payload too large: %d", len(payload))
	}
	var hdr [HeaderLen]byte
	binary.LittleEndian.PutUint32(hdr[0:4], uint32(len(payload)))
	hdr[4] = Version
	hdr[5] = msgType
	binary.LittleEndian.PutUint16(hdr[6:8], flags)
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	if len(payload) > 0 {
		if _, err := w.Write(payload); err != nil {
			return err
		}
	}
	return nil
}

func WriteJSON(w io.Writer, msgType byte, flags uint16, obj any) error {
	raw, err := json.Marshal(obj)
	if err != nil {
		return err
	}
	return WriteFrame(w, msgType, flags, raw)
}

func ReadFrame(r io.Reader) (Frame, error) {
	var hdr [HeaderLen]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return Frame{}, err
	}
	pLen := binary.LittleEndian.Uint32(hdr[0:4])
	ver := hdr[4]
	msgType := hdr[5]
	flags := binary.LittleEndian.Uint16(hdr[6:8])
	if ver != Version {
		return Frame{}, fmt.Errorf("unsupported ipc version 0x%02x", ver)
	}
	if pLen > MaxPayloadLen {
		return Frame{}, fmt.Errorf("ipc payload exceeds limit (%d)", pLen)
	}
	var payload []byte
	if pLen > 0 {
		payload = make([]byte, pLen)
		if _, err := io.ReadFull(r, payload); err != nil {
			return Frame{}, err
		}
	}
	return Frame{Version: ver, Type: msgType, Flags: flags, Payload: payload}, nil
}

func DecodeMousePacket(payload []byte) (MousePacket, error) {
	if len(payload) < 20 {
		return MousePacket{}, errors.New("mouse packet too short")
	}
	return MousePacket{
		EventType: payload[0],
		Button:    payload[1],
		Modifiers: binary.LittleEndian.Uint16(payload[2:4]),
		XNorm:     math.Float32frombits(binary.LittleEndian.Uint32(payload[4:8])),
		YNorm:     math.Float32frombits(binary.LittleEndian.Uint32(payload[8:12])),
		DeltaX:    math.Float32frombits(binary.LittleEndian.Uint32(payload[12:16])),
		DeltaY:    math.Float32frombits(binary.LittleEndian.Uint32(payload[16:20])),
	}, nil
}

func EncodeVideoAU(au VideoAU) (uint16, []byte) {
	var flags uint16
	switch au.Codec {
	case "h265", "hevc":
		flags |= VideoCodecH265
	case "av1":
		flags |= VideoCodecAV1
	default:
		flags |= VideoCodecH264
	}
	if au.Keyframe {
		flags |= VideoFlagIDR
	}
	if au.Hardware {
		flags |= VideoFlagHW
	}
	buf := make([]byte, 16+len(au.Data))
	binary.LittleEndian.PutUint64(buf[0:8], au.PTSUs)
	binary.LittleEndian.PutUint32(buf[8:12], au.DurationUs)
	binary.LittleEndian.PutUint16(buf[12:14], au.Width)
	binary.LittleEndian.PutUint16(buf[14:16], au.Height)
	copy(buf[16:], au.Data)
	return flags, buf
}

func EncodeSnapshotResp(reqID uint32, logicalW, logicalH, imgW, imgH int, scale float32, pngData []byte) []byte {
	if scale <= 0 {
		scale = 1.0
	}
	buf := make([]byte, 16+len(pngData))
	binary.LittleEndian.PutUint32(buf[0:4], reqID)
	binary.LittleEndian.PutUint16(buf[4:6], uint16(logicalW))
	binary.LittleEndian.PutUint16(buf[6:8], uint16(logicalH))
	binary.LittleEndian.PutUint16(buf[8:10], uint16(imgW))
	binary.LittleEndian.PutUint16(buf[10:12], uint16(imgH))
	binary.LittleEndian.PutUint32(buf[12:16], math.Float32bits(scale))
	copy(buf[16:], pngData)
	return buf
}
