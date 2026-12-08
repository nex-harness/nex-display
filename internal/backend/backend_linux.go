//go:build linux

package backend

import (
	"bytes"
	"context"
	"fmt"
	"image"
	"image/png"
	"math"
	"os"
	"os/exec"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/nex-harness/nex-display/internal/ipc"
)

type linuxBackend struct {
	mu           sync.Mutex
	isWayland    bool
	displayEnv   string
	hasGrim      bool
	hasXrandr    bool
	hasImport    bool
	hasFFmpeg    bool
	hasXdotool   bool
	hasYdotool   bool
	hasWtype     bool
	hasXclip     bool
	hasWlCopy    bool
	hasDRMRender bool
}

func New() Backend {
	b := &linuxBackend{
		isWayland:  strings.TrimSpace(os.Getenv("WAYLAND_DISPLAY")) != "",
		displayEnv: strings.TrimSpace(os.Getenv("DISPLAY")),
	}
	_, err := exec.LookPath("grim")
	b.hasGrim = err == nil
	_, err = exec.LookPath("xrandr")
	b.hasXrandr = err == nil
	_, err = exec.LookPath("import")
	b.hasImport = err == nil
	_, err = exec.LookPath("ffmpeg")
	b.hasFFmpeg = err == nil
	_, err = exec.LookPath("xdotool")
	b.hasXdotool = err == nil
	_, err = exec.LookPath("ydotool")
	b.hasYdotool = err == nil
	_, err = exec.LookPath("wtype")
	b.hasWtype = err == nil
	_, err = exec.LookPath("xclip")
	b.hasXclip = err == nil
	_, err = exec.LookPath("wl-copy")
	b.hasWlCopy = err == nil
	if _, err := os.Stat("/dev/dri/renderD128"); err == nil {
		b.hasDRMRender = true
	}
	return b
}

func (b *linuxBackend) Name() string {
	if b.isWayland {
		return "linux_wayland"
	}
	if b.displayEnv != "" {
		return "linux_x11"
	}
	return "linux_headless"
}

func (b *linuxBackend) HasGPU() bool {
	return b.hasDRMRender
}

func (b *linuxBackend) Permissions() (bool, bool) {
	canCapture := (b.isWayland && b.hasGrim) || (b.displayEnv != "" && (b.hasFFmpeg || b.hasImport))
	canInput := (b.isWayland && (b.hasYdotool || b.hasWtype)) || (b.displayEnv != "" && b.hasXdotool)
	return canCapture, canInput
}

var xrandrMonitorRe = regexp.MustCompile(`^(\S+)\s+connected\s+(primary\s+)?(\d+)x(\d+)\+(\d+)\+(\d+)`)

func (b *linuxBackend) Displays() []ipc.DisplayInfo {
	var out []ipc.DisplayInfo
	if !b.isWayland && b.displayEnv != "" && b.hasXrandr {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		raw, err := exec.CommandContext(ctx, "xrandr", "--query").Output()
		cancel()
		if err == nil {
			for _, line := range strings.Split(string(raw), "\n") {
				m := xrandrMonitorRe.FindStringSubmatch(strings.TrimSpace(line))
				if len(m) == 7 {
					w, _ := strconv.Atoi(m[3])
					h, _ := strconv.Atoi(m[4])
					x, _ := strconv.Atoi(m[5])
					y, _ := strconv.Atoi(m[6])
					out = append(out, ipc.DisplayInfo{
						ID:          m[1],
						Name:        m[1],
						X:           x,
						Y:           y,
						Width:       w,
						Height:      h,
						ScaleFactor: 1.0,
						Primary:     strings.TrimSpace(m[2]) == "primary",
					})
				}
			}
		}
	}
	if len(out) == 0 {
		out = append(out, ipc.DisplayInfo{
			ID:          "1",
			Name:        "Display 1",
			X:           0,
			Y:           0,
			Width:       1920,
			Height:      1080,
			ScaleFactor: 1.0,
			Primary:     true,
		})
	}
	return out
}

func (b *linuxBackend) resolveDisplay(displayID string) ipc.DisplayInfo {
	all := b.Displays()
	if displayID != "" {
		for _, d := range all {
			if d.ID == displayID {
				return d
			}
		}
	}
	for _, d := range all {
		if d.Primary {
			return d
		}
	}
	return all[0]
}

func (b *linuxBackend) CaptureRGBA(displayID string, targetW, targetH int) (*image.RGBA, ipc.DisplayInfo, error) {
	b.mu.Lock()
	defer b.mu.Unlock()

	disp := b.resolveDisplay(displayID)
	ctx, cancel := context.WithTimeout(context.Background(), 4*time.Second)
	defer cancel()

	var pngBytes []byte
	var err error

	if b.isWayland && b.hasGrim {
		args := []string{"-t", "png"}
		if disp.ID != "" && disp.ID != "1" {
			args = append(args, "-o", disp.ID)
		}
		args = append(args, "-")
		pngBytes, err = exec.CommandContext(ctx, "grim", args...).Output()
	} else if b.displayEnv != "" && b.hasFFmpeg {
		input := fmt.Sprintf("%s+%d,%d", b.displayEnv, disp.X, disp.Y)
		args := []string{
			"-hide_banner", "-loglevel", "error",
			"-f", "x11grab",
			"-video_size", fmt.Sprintf("%dx%d", disp.Width, disp.Height),
			"-i", input,
			"-frames:v", "1",
			"-f", "image2pipe",
			"-vcodec", "png",
			"pipe:1",
		}
		pngBytes, err = exec.CommandContext(ctx, "ffmpeg", args...).Output()
	} else if b.displayEnv != "" && b.hasImport {
		geom := fmt.Sprintf("%dx%d+%d+%d", disp.Width, disp.Height, disp.X, disp.Y)
		pngBytes, err = exec.CommandContext(ctx, "import", "-window", "root", "-crop", geom, "png:-").Output()
	} else {
		return nil, disp, fmt.Errorf("no Linux screen capture backend available (set DISPLAY/WAYLAND_DISPLAY and install ffmpeg or grim)")
	}
	if err != nil {
		return nil, disp, fmt.Errorf("linux capture failed: %w", err)
	}

	decoded, err := png.Decode(bytes.NewReader(pngBytes))
	if err != nil {
		return nil, disp, fmt.Errorf("decode captured png: %w", err)
	}
	bounds := decoded.Bounds()
	rgba := image.NewRGBA(image.Rect(0, 0, bounds.Dx(), bounds.Dy()))
	for y := bounds.Min.Y; y < bounds.Max.Y; y++ {
		for x := bounds.Min.X; x < bounds.Max.X; x++ {
			rgba.Set(x-bounds.Min.X, y-bounds.Min.Y, decoded.At(x, y))
		}
	}
	if targetW > 0 && targetH > 0 && (targetW != rgba.Bounds().Dx() || targetH != rgba.Bounds().Dy()) {
		rgba = ScaleRGBA(rgba, targetW, targetH)
	}
	return rgba, disp, nil
}

func (b *linuxBackend) InjectMouse(pkt ipc.MousePacket, displayID string) error {
	disp := b.resolveDisplay(displayID)
	xn := math.Max(0, math.Min(1, float64(pkt.XNorm)))
	yn := math.Max(0, math.Min(1, float64(pkt.YNorm)))
	px := disp.X + int(math.Round(xn*float64(disp.Width)))
	py := disp.Y + int(math.Round(yn*float64(disp.Height)))

	if !b.isWayland && b.hasXdotool {
		return b.xdotoolMouse(pkt, px, py)
	}
	if b.hasYdotool {
		return b.ydotoolMouse(pkt, px, py)
	}
	return fmt.Errorf("no Linux input injector installed (install xdotool for X11 or ydotool for Wayland)")
}

func (b *linuxBackend) xdotoolMouse(pkt ipc.MousePacket, px, py int) error {
	btn := "1"
	switch pkt.Button {
	case ipc.MouseBtnMiddle:
		btn = "2"
	case ipc.MouseBtnRight:
		btn = "3"
	case ipc.MouseBtnBack:
		btn = "8"
	case ipc.MouseBtnForward:
		btn = "9"
	}
	var args []string
	switch pkt.EventType {
	case ipc.MouseMove:
		args = []string{"mousemove", "--sync", strconv.Itoa(px), strconv.Itoa(py)}
	case ipc.MouseDown:
		args = []string{"mousemove", "--sync", strconv.Itoa(px), strconv.Itoa(py), "mousedown", btn}
	case ipc.MouseUp:
		args = []string{"mousemove", "--sync", strconv.Itoa(px), strconv.Itoa(py), "mouseup", btn}
	case ipc.MouseWheel:
		wheelBtn := "5" // down
		if pkt.DeltaY > 0 {
			wheelBtn = "4" // up
		}
		repeat := int(math.Max(1, math.Abs(float64(pkt.DeltaY))))
		args = []string{"mousemove", "--sync", strconv.Itoa(px), strconv.Itoa(py), "click", "--repeat", strconv.Itoa(repeat), wheelBtn}
	default:
		return nil
	}
	return exec.Command("xdotool", args...).Run()
}

func (b *linuxBackend) ydotoolMouse(pkt ipc.MousePacket, px, py int) error {
	_ = exec.Command("ydotool", "mousemove", "-a", "-x", strconv.Itoa(px), "-y", strconv.Itoa(py)).Run()
	switch pkt.EventType {
	case ipc.MouseDown:
		code := "0x40" // left down
		if pkt.Button == ipc.MouseBtnRight {
			code = "0x41"
		} else if pkt.Button == ipc.MouseBtnMiddle {
			code = "0x42"
		}
		return exec.Command("ydotool", "click", code).Run()
	case ipc.MouseUp:
		code := "0x80" // left up
		if pkt.Button == ipc.MouseBtnRight {
			code = "0x81"
		} else if pkt.Button == ipc.MouseBtnMiddle {
			code = "0x82"
		}
		return exec.Command("ydotool", "click", code).Run()
	}
	return nil
}

func (b *linuxBackend) InjectKey(pkt ipc.KeyPacket) error {
	if !b.isWayland && b.hasXdotool {
		sym := mapKeyToX11Keysym(pkt.Code, pkt.Key)
		if sym == "" {
			return nil
		}
		parts := []string{}
		if (pkt.Modifiers & ipc.ModCtrl) != 0 {
			parts = append(parts, "ctrl")
		}
		if (pkt.Modifiers & ipc.ModAlt) != 0 {
			parts = append(parts, "alt")
		}
		if (pkt.Modifiers & ipc.ModShift) != 0 {
			parts = append(parts, "shift")
		}
		if (pkt.Modifiers & ipc.ModMeta) != 0 {
			parts = append(parts, "super")
		}
		parts = append(parts, sym)
		combo := strings.Join(parts, "+")
		action := "keydown"
		if !pkt.Down {
			action = "keyup"
		}
		return exec.Command("xdotool", action, combo).Run()
	}
	return nil
}

func (b *linuxBackend) InjectText(text string) error {
	if text == "" {
		return nil
	}
	if !b.isWayland && b.hasXdotool {
		return exec.Command("xdotool", "type", "--clearmodifiers", "--delay", "5", "--", text).Run()
	}
	if b.hasWtype {
		return exec.Command("wtype", text).Run()
	}
	if b.hasYdotool {
		return exec.Command("ydotool", "type", text).Run()
	}
	return fmt.Errorf("no Linux text input tool available (install xdotool, wtype, or ydotool)")
}

func (b *linuxBackend) SetClipboard(text string) error {
	var cmd *exec.Cmd
	if b.isWayland && b.hasWlCopy {
		cmd = exec.Command("wl-copy")
	} else if b.hasXclip {
		cmd = exec.Command("xclip", "-selection", "clipboard")
	} else {
		return nil
	}
	cmd.Stdin = strings.NewReader(text)
	return cmd.Run()
}

func mapKeyToX11Keysym(code, key string) string {
	k := strings.ToLower(strings.TrimSpace(key))
	if k == "" {
		k = strings.ToLower(strings.TrimSpace(code))
	}
	if len(k) == 1 {
		if k == " " {
			return "space"
		}
		return k
	}
	switch k {
	case "return", "enter":
		return "Return"
	case "escape", "esc":
		return "Escape"
	case "backspace":
		return "BackSpace"
	case "tab":
		return "Tab"
	case "space":
		return "space"
	case "delete", "forwarddelete":
		return "Delete"
	case "left", "arrowleft":
		return "Left"
	case "right", "arrowright":
		return "Right"
	case "up", "arrowup":
		return "Up"
	case "down", "arrowdown":
		return "Down"
	case "home":
		return "Home"
	case "end":
		return "End"
	case "pageup":
		return "Page_Up"
	case "pagedown":
		return "Page_Down"
	}
	if strings.HasPrefix(k, "f") && len(k) <= 3 {
		return strings.ToUpper(k)
	}
	return ""
}
