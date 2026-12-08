package encoder

import (
	"bytes"
	"context"
	"fmt"
	"io"
	"os/exec"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/nex-harness/nex-display/internal/ipc"
)

// Candidate describes one FFmpeg video encoder usable on the current machine.
type Candidate struct {
	Codec    string   // "h264" | "h265" | "av1"
	FFmpeg   string   // e.g. "h264_nvenc", "h264_mf", "h264_vaapi", "libx264"
	Hardware bool
	Driver   string
	Priority int
	ExtraOut []string // encoder-specific low-latency args
}

// ProbeFFmpeg checks whether ffmpeg is installed and which hardware/software video encoders are available.
func ProbeFFmpeg() (string, []Candidate) {
	bin, err := exec.LookPath("ffmpeg")
	if err != nil {
		return "", nil
	}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	out, err := exec.CommandContext(ctx, bin, "-hide_banner", "-encoders").Output()
	if err != nil {
		return bin, nil
	}
	text := string(out)
	has := func(name string) bool {
		return strings.Contains(text, " "+name+" ")
	}

	var all []Candidate
	switch runtime.GOOS {
	case "windows":
		if has("hevc_nvenc") {
			all = append(all, Candidate{Codec: "h265", FFmpeg: "hevc_nvenc", Hardware: true, Driver: "nvenc", Priority: 110, ExtraOut: []string{"-preset", "p1", "-tune", "ull", "-zerolatency", "1"}})
		}
		if has("h264_nvenc") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_nvenc", Hardware: true, Driver: "nvenc", Priority: 105, ExtraOut: []string{"-preset", "p1", "-tune", "ull", "-zerolatency", "1"}})
		}
		if has("hevc_mf") {
			all = append(all, Candidate{Codec: "h265", FFmpeg: "hevc_mf", Hardware: true, Driver: "mediafoundation", Priority: 98, ExtraOut: []string{"-rate_control", "cbr"}})
		}
		if has("h264_mf") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_mf", Hardware: true, Driver: "mediafoundation", Priority: 95, ExtraOut: []string{"-rate_control", "cbr"}})
		}
		if has("h264_qsv") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_qsv", Hardware: true, Driver: "qsv", Priority: 92, ExtraOut: []string{"-preset", "veryfast"}})
		}
		if has("h264_amf") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_amf", Hardware: true, Driver: "amf", Priority: 90, ExtraOut: []string{"-usage", "ultralowlatency"}})
		}
	case "linux":
		if has("hevc_nvenc") {
			all = append(all, Candidate{Codec: "h265", FFmpeg: "hevc_nvenc", Hardware: true, Driver: "nvenc", Priority: 110, ExtraOut: []string{"-preset", "p1", "-tune", "ull", "-zerolatency", "1"}})
		}
		if has("h264_nvenc") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_nvenc", Hardware: true, Driver: "nvenc", Priority: 105, ExtraOut: []string{"-preset", "p1", "-tune", "ull", "-zerolatency", "1"}})
		}
		if has("hevc_vaapi") {
			all = append(all, Candidate{Codec: "h265", FFmpeg: "hevc_vaapi", Hardware: true, Driver: "vaapi", Priority: 98})
		}
		if has("h264_vaapi") {
			all = append(all, Candidate{Codec: "h264", FFmpeg: "h264_vaapi", Hardware: true, Driver: "vaapi", Priority: 95})
		}
	}

	// Universal software fallbacks (always verified against actual ffmpeg build)
	if has("libx264") {
		all = append(all, Candidate{Codec: "h264", FFmpeg: "libx264", Hardware: false, Driver: "libx264", Priority: 60, ExtraOut: []string{"-preset", "ultrafast", "-tune", "zerolatency", "-x264-params", "repeat-headers=1:scenecut=0"}})
	}
	if has("libopenh264") {
		all = append(all, Candidate{Codec: "h264", FFmpeg: "libopenh264", Hardware: false, Driver: "openh264", Priority: 50})
	}
	if has("libx265") {
		all = append(all, Candidate{Codec: "h265", FFmpeg: "libx265", Hardware: false, Driver: "libx265", Priority: 45, ExtraOut: []string{"-preset", "ultrafast", "-tune", "zerolatency"}})
	}
	return bin, all
}

func CapabilitiesFromCandidates(cands []Candidate) []ipc.CodecCapability {
	out := make([]ipc.CodecCapability, 0, len(cands))
	for _, c := range cands {
		accel := "software"
		if c.Hardware {
			accel = "hardware"
		}
		out = append(out, ipc.CodecCapability{
			Codec:    c.Codec,
			Hardware: c.Hardware,
			Software: !c.Hardware,
			HWDriver: c.Driver,
			Accel:    accel,
			Encoder:  c.FFmpeg,
			Priority: c.Priority,
		})
	}
	return out
}

func SelectCandidate(cands []Candidate, prefCodec string, tier string) *Candidate {
	if len(cands) == 0 {
		return nil
	}
	pref := strings.ToLower(strings.TrimSpace(prefCodec))
	if pref == "hevc" {
		pref = "h265"
	}
	tier = strings.ToLower(strings.TrimSpace(tier))

	var best *Candidate
	for i := range cands {
		c := &cands[i]
		if tier == "hardware" && !c.Hardware {
			continue
		}
		if tier == "software" && c.Hardware {
			continue
		}
		if pref != "" && pref != "auto" && c.Codec != pref {
			continue
		}
		if best == nil || c.Priority > best.Priority {
			best = c
		}
	}
	if best == nil {
		// Fallback to highest priority available (usually libx264 / libopenh264)
		for i := range cands {
			if best == nil || cands[i].Priority > best.Priority {
				best = &cands[i]
			}
		}
	}
	return best
}

// PipeEncoder feeds raw RGBA frames into an FFmpeg subprocess stdin and parses
// real-time Annex-B H.264 / H.265 Access Units from stdout.
type PipeEncoder struct {
	mu         sync.Mutex
	ffmpegBin  string
	cand       Candidate
	width      int
	height     int
	fps        int
	bitrateBps uint32
	cmd        *exec.Cmd
	stdin      io.WriteCloser
	cancel     context.CancelFunc
	onAU       func(ipc.VideoAU)
	startTime  time.Time
}

func NewPipeEncoder(ffmpegBin string, cand Candidate, width, height, fps int, bitrateBps uint32, onAU func(ipc.VideoAU)) (*PipeEncoder, error) {
	if width <= 0 || height <= 0 {
		return nil, fmt.Errorf("invalid encoder dimensions %dx%d", width, height)
	}
	// Ensure even dimensions for YUV420P encoders
	width = (width / 2) * 2
	height = (height / 2) * 2
	if width < 64 {
		width = 64
	}
	if height < 64 {
		height = 64
	}
	if fps <= 0 {
		fps = 30
	}
	if bitrateBps < 300_000 {
		bitrateBps = 3_000_000
	}

	e := &PipeEncoder{
		ffmpegBin:  ffmpegBin,
		cand:       cand,
		width:      width,
		height:     height,
		fps:        fps,
		bitrateBps: bitrateBps,
		onAU:       onAU,
		startTime:  time.Now(),
	}
	if err := e.startProcess(); err != nil {
		return nil, err
	}
	return e, nil
}

func (e *PipeEncoder) startProcess() error {
	ctx, cancel := context.WithCancel(context.Background())
	args := []string{
		"-hide_banner", "-loglevel", "error",
		"-f", "rawvideo",
		"-pix_fmt", "rgba",
		"-s", fmt.Sprintf("%dx%d", e.width, e.height),
		"-r", strconv.Itoa(e.fps),
		"-i", "pipe:0",
		"-an",
		"-c:v", e.cand.FFmpeg,
		"-pix_fmt", "yuv420p",
		"-g", strconv.Itoa(e.fps * 2),
		"-b:v", strconv.FormatUint(uint64(e.bitrateBps), 10),
		"-maxrate", strconv.FormatUint(uint64(e.bitrateBps), 10),
		"-bufsize", strconv.FormatUint(uint64(e.bitrateBps/2), 10),
	}
	args = append(args, e.cand.ExtraOut...)
	outFmt := "h264"
	if e.cand.Codec == "h265" {
		outFmt = "hevc"
	}
	args = append(args, "-f", outFmt, "pipe:1")

	cmd := exec.CommandContext(ctx, e.ffmpegBin, args...)
	stdin, err := cmd.StdinPipe()
	if err != nil {
		cancel()
		return err
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		cancel()
		return err
	}
	if err := cmd.Start(); err != nil {
		cancel()
		return err
	}

	e.cmd = cmd
	e.stdin = stdin
	e.cancel = cancel

	go e.readAnnexBLoop(stdout)
	return nil
}

func (e *PipeEncoder) Width() int     { return e.width }
func (e *PipeEncoder) Height() int    { return e.height }
func (e *PipeEncoder) Codec() string  { return e.cand.Codec }
func (e *PipeEncoder) Hardware() bool { return e.cand.Hardware }

func (e *PipeEncoder) WriteRGBA(rgba []byte) error {
	e.mu.Lock()
	w := e.stdin
	e.mu.Unlock()
	if w == nil {
		return io.ErrClosedPipe
	}
	expected := e.width * e.height * 4
	if len(rgba) != expected {
		return fmt.Errorf("rgba size mismatch: got %d want %d", len(rgba), expected)
	}
	_, err := w.Write(rgba)
	return err
}

func (e *PipeEncoder) ForceIDR() error {
	// Restarting pipe encoder guarantees an immediate SPS/PPS + IDR frame on all FFmpeg backends.
	e.mu.Lock()
	defer e.mu.Unlock()
	e.stopLocked()
	return e.startProcess()
}

func (e *PipeEncoder) Close() {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.stopLocked()
}

func (e *PipeEncoder) stopLocked() {
	if e.stdin != nil {
		_ = e.stdin.Close()
		e.stdin = nil
	}
	if e.cancel != nil {
		e.cancel()
		e.cancel = nil
	}
	if e.cmd != nil {
		_ = e.cmd.Wait()
		e.cmd = nil
	}
}

// readAnnexBLoop splits the raw Annex-B byte stream into individual access units
// (grouping parameter sets SPS/PPS/VPS with their following IDR slice).
func (e *PipeEncoder) readAnnexBLoop(r io.Reader) {
	buf := make([]byte, 256*1024)
	var acc []byte
	var pendingAU []byte
	hasVCL := false
	isIDR := false
	startCode3 := []byte{0x00, 0x00, 0x01}
	findStartCode := func(b []byte) (pos int, scLen int) {
		idx := bytes.Index(b, startCode3)
		if idx < 0 {
			return -1, 0
		}
		if idx > 0 && b[idx-1] == 0x00 {
			return idx - 1, 4
		}
		return idx, 3
	}

	flush := func() {
		if len(pendingAU) == 0 {
			return
		}
		if e.onAU != nil {
			cp := make([]byte, len(pendingAU))
			copy(cp, pendingAU)
			e.onAU(ipc.VideoAU{
				Codec:      e.cand.Codec,
				Keyframe:   isIDR,
				Hardware:   e.cand.Hardware,
				PTSUs:      uint64(time.Since(e.startTime).Microseconds()),
				DurationUs: uint32(1_000_000 / max(1, e.fps)),
				Width:      uint16(e.width),
				Height:     uint16(e.height),
				Data:       cp,
			})
		}
		pendingAU = pendingAU[:0]
		hasVCL = false
		isIDR = false
	}

	processNAL := func(nal []byte, scLen int) {
		if len(nal) <= scLen {
			return
		}
		hdrByte := nal[scLen]
		var naluType byte
		var isParamSet, isSlice, isKeySlice bool
		if e.cand.Codec == "h265" {
			naluType = (hdrByte >> 1) & 0x3F
			isParamSet = naluType == 32 || naluType == 33 || naluType == 34 // VPS/SPS/PPS
			isKeySlice = naluType >= 16 && naluType <= 21                    // BLA/IDR/CRA
			isSlice = naluType <= 31
		} else {
			naluType = hdrByte & 0x1F
			isParamSet = naluType == 7 || naluType == 8 || naluType == 6 // SPS/PPS/SEI
			isKeySlice = naluType == 5                                    // IDR
			isSlice = naluType == 1 || naluType == 5
		}

		if (isParamSet || isSlice) && hasVCL {
			flush()
		}
		// Normalize 3-byte start codes to 4-byte Annex-B start codes for broad RTP packetizer compatibility.
		if scLen == 3 {
			pendingAU = append(pendingAU, 0x00)
		}
		pendingAU = append(pendingAU, nal...)
		if isSlice {
			hasVCL = true
		}
		if isKeySlice {
			isIDR = true
		}
	}

	for {
		n, err := r.Read(buf)
		if n > 0 {
			acc = append(acc, buf[:n]...)
			for {
				idx1, sc1 := findStartCode(acc)
				if idx1 < 0 {
					break
				}
				idx2Rel, _ := findStartCode(acc[idx1+sc1:])
				if idx2Rel < 0 {
					if idx1 > 0 {
						acc = acc[idx1:]
					}
					break
				}
				end := idx1 + sc1 + idx2Rel
				processNAL(acc[idx1:end], sc1)
				acc = acc[end:]
			}
		}
		if err != nil {
			if idx1, sc1 := findStartCode(acc); idx1 >= 0 && len(acc[idx1:]) > sc1 {
				processNAL(acc[idx1:], sc1)
			}
			flush()
			return
		}
	}
}
