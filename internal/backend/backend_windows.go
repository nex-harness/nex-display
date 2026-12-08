//go:build windows

package backend

import (
	"fmt"
	"image"
	"math"
	"strings"
	"sync"
	"syscall"
	"unicode/utf16"
	"unsafe"

	"github.com/nex-harness/nex-display/internal/ipc"
	"golang.org/x/sys/windows"
)

var (
	user32 = windows.NewLazySystemDLL("user32.dll")
	gdi32  = windows.NewLazySystemDLL("gdi32.dll")
	shcore = windows.NewLazySystemDLL("shcore.dll")
	kernel = windows.NewLazySystemDLL("kernel32.dll")

	procSetProcessDpiAwarenessContext = user32.NewProc("SetProcessDpiAwarenessContext")
	procEnumDisplayMonitors           = user32.NewProc("EnumDisplayMonitors")
	procGetMonitorInfoW               = user32.NewProc("GetMonitorInfoW")
	procGetDC                         = user32.NewProc("GetDC")
	procReleaseDC                     = user32.NewProc("ReleaseDC")
	procGetSystemMetrics              = user32.NewProc("GetSystemMetrics")
	procSendInput                     = user32.NewProc("SendInput")
	procOpenClipboard                 = user32.NewProc("OpenClipboard")
	procEmptyClipboard                = user32.NewProc("EmptyClipboard")
	procSetClipboardData              = user32.NewProc("SetClipboardData")
	procCloseClipboard                = user32.NewProc("CloseClipboard")

	procCreateCompatibleDC     = gdi32.NewProc("CreateCompatibleDC")
	procDeleteDC               = gdi32.NewProc("DeleteDC")
	procCreateCompatibleBitmap = gdi32.NewProc("CreateCompatibleBitmap")
	procSelectObject           = gdi32.NewProc("SelectObject")
	procDeleteObject           = gdi32.NewProc("DeleteObject")
	procBitBlt                 = gdi32.NewProc("BitBlt")
	procGetDIBits              = gdi32.NewProc("GetDIBits")

	procGetDpiForMonitor = shcore.NewProc("GetDpiForMonitor")

	procGlobalAlloc  = kernel.NewProc("GlobalAlloc")
	procGlobalLock   = kernel.NewProc("GlobalLock")
	procGlobalUnlock = kernel.NewProc("GlobalUnlock")
)

const (
	smXVirtualScreen  = 76
	smYVirtualScreen  = 77
	smCXVirtualScreen = 78
	smCYVirtualScreen = 79

	srccopy    = 0x00CC0020
	captureBlt = 0x40000000
	biRGB      = 0
	dibRGBCols = 0

	inputMouse    = 0
	inputKeyboard = 1

	mouseeventfMove       = 0x0001
	mouseeventfLeftDown   = 0x0002
	mouseeventfLeftUp     = 0x0004
	mouseeventfRightDown  = 0x0008
	mouseeventfRightUp    = 0x0010
	mouseeventfMiddleDown = 0x0020
	mouseeventfMiddleUp   = 0x0040
	mouseeventfXDown      = 0x0080
	mouseeventfXUp        = 0x0100
	mouseeventfWheel      = 0x0800
	mouseeventfHWheel     = 0x01000
	mouseeventfVirtual    = 0x4000
	mouseeventfAbsolute   = 0x8000

	keyeventfExtendedKey = 0x0001
	keyeventfKeyUp       = 0x0002
	keyeventfUnicode     = 0x0004

	cfUnicodeText = 13
	gmemMoveable  = 0x0002
)

type winRect struct {
	Left   int32
	Top    int32
	Right  int32
	Bottom int32
}

type monitorInfoExW struct {
	CbSize    uint32
	RcMonitor winRect
	RcWork    winRect
	DwFlags   uint32
	SzDevice  [32]uint16
}

type bitmapInfoHeader struct {
	BiSize          uint32
	BiWidth         int32
	BiHeight        int32
	BiPlanes        uint16
	BiBitCount      uint16
	BiCompression   uint32
	BiSizeImage     uint32
	BiXPelsPerMeter int32
	BiYPelsPerMeter int32
	BiClrUsed       uint32
	BiClrImportant  uint32
}

type bitmapInfo struct {
	BmiHeader bitmapInfoHeader
	BmiColors [1]uint32
}

// Win32 INPUT struct on 64-bit Windows is 40 bytes (4B type + 4B pad + 32B union).
type mouseInput struct {
	Dx          int32
	Dy          int32
	MouseData   uint32
	DwFlags     uint32
	Time        uint32
	DwExtraInfo uintptr
}

type keybdInput struct {
	WVk         uint16
	WScan       uint16
	DwFlags     uint32
	Time        uint32
	DwExtraInfo uintptr
}

type winInput struct {
	Type uint32
	_    uint32
	Raw  [32]byte
}

type windowsBackend struct {
	mu sync.Mutex
}

func New() Backend {
	// Enable Per-Monitor DPI awareness v2 so coordinates and monitor bounds are exact physical pixels.
	// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = -4
	if procSetProcessDpiAwarenessContext.Find() == nil {
		_, _, _ = procSetProcessDpiAwarenessContext.Call(^uintptr(3))
	}
	return &windowsBackend{}
}

func (b *windowsBackend) Name() string { return "windows_gdi" }

func (b *windowsBackend) HasGPU() bool { return true }

func (b *windowsBackend) Permissions() (bool, bool) { return true, true }

func (b *windowsBackend) Displays() []ipc.DisplayInfo {
	var displays []ipc.DisplayInfo
	idx := 0
	cb := syscall.NewCallback(func(hMon uintptr, _ uintptr, _ *winRect, _ uintptr) uintptr {
		var mi monitorInfoExW
		mi.CbSize = uint32(unsafe.Sizeof(mi))
		ret, _, _ := procGetMonitorInfoW.Call(hMon, uintptr(unsafe.Pointer(&mi)))
		if ret != 0 {
			idx++
			scale := 1.0
			if procGetDpiForMonitor.Find() == nil {
				var dpiX, dpiY uint32
				if r, _, _ := procGetDpiForMonitor.Call(hMon, 0, uintptr(unsafe.Pointer(&dpiX)), uintptr(unsafe.Pointer(&dpiY))); r == 0 && dpiX > 0 {
					scale = float64(dpiX) / 96.0
				}
			}
			name := syscall.UTF16ToString(mi.SzDevice[:])
			if name == "" {
				name = fmt.Sprintf("Display %d", idx)
			}
			w := int(mi.RcMonitor.Right - mi.RcMonitor.Left)
			h := int(mi.RcMonitor.Bottom - mi.RcMonitor.Top)
			displays = append(displays, ipc.DisplayInfo{
				ID:          fmt.Sprintf("%d", idx),
				Name:        name,
				X:           int(mi.RcMonitor.Left),
				Y:           int(mi.RcMonitor.Top),
				Width:       w,
				Height:      h,
				ScaleFactor: scale,
				Primary:     (mi.DwFlags & 1) != 0,
			})
		}
		return 1
	})
	_, _, _ = procEnumDisplayMonitors.Call(0, 0, cb, 0)
	if len(displays) == 0 {
		w, _, _ := procGetSystemMetrics.Call(0)
		h, _, _ := procGetSystemMetrics.Call(1)
		if w == 0 {
			w = 1920
		}
		if h == 0 {
			h = 1080
		}
		displays = append(displays, ipc.DisplayInfo{
			ID:          "1",
			Name:        "Primary Display",
			X:           0,
			Y:           0,
			Width:       int(w),
			Height:      int(h),
			ScaleFactor: 1.0,
			Primary:     true,
		})
	}
	return displays
}

func (b *windowsBackend) resolveDisplay(displayID string) ipc.DisplayInfo {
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

func (b *windowsBackend) CaptureRGBA(displayID string, targetW, targetH int) (*image.RGBA, ipc.DisplayInfo, error) {
	b.mu.Lock()
	defer b.mu.Unlock()

	disp := b.resolveDisplay(displayID)
	if disp.Width <= 0 || disp.Height <= 0 {
		return nil, disp, fmt.Errorf("invalid display bounds %dx%d", disp.Width, disp.Height)
	}

	hdcScreen, _, _ := procGetDC.Call(0)
	if hdcScreen == 0 {
		return nil, disp, fmt.Errorf("GetDC(0) failed")
	}
	defer procReleaseDC.Call(0, hdcScreen)

	hdcMem, _, _ := procCreateCompatibleDC.Call(hdcScreen)
	if hdcMem == 0 {
		return nil, disp, fmt.Errorf("CreateCompatibleDC failed")
	}
	defer procDeleteDC.Call(hdcMem)

	hBmp, _, _ := procCreateCompatibleBitmap.Call(hdcScreen, uintptr(disp.Width), uintptr(disp.Height))
	if hBmp == 0 {
		return nil, disp, fmt.Errorf("CreateCompatibleBitmap failed")
	}
	defer procDeleteObject.Call(hBmp)

	oldObj, _, _ := procSelectObject.Call(hdcMem, hBmp)
	defer procSelectObject.Call(hdcMem, oldObj)

	ret, _, err := procBitBlt.Call(
		hdcMem,
		0, 0,
		uintptr(disp.Width), uintptr(disp.Height),
		hdcScreen,
		uintptr(disp.X), uintptr(disp.Y),
		srccopy|captureBlt,
	)
	if ret == 0 {
		return nil, disp, fmt.Errorf("BitBlt failed: %v", err)
	}

	var bi bitmapInfo
	bi.BmiHeader.BiSize = uint32(unsafe.Sizeof(bi.BmiHeader))
	bi.BmiHeader.BiWidth = int32(disp.Width)
	bi.BmiHeader.BiHeight = -int32(disp.Height) // top-down DIB
	bi.BmiHeader.BiPlanes = 1
	bi.BmiHeader.BiBitCount = 32
	bi.BmiHeader.BiCompression = biRGB

	buf := make([]byte, disp.Width*disp.Height*4)
	lines, _, err := procGetDIBits.Call(
		hdcMem,
		hBmp,
		0,
		uintptr(disp.Height),
		uintptr(unsafe.Pointer(&buf[0])),
		uintptr(unsafe.Pointer(&bi)),
		dibRGBCols,
	)
	if lines == 0 {
		return nil, disp, fmt.Errorf("GetDIBits failed: %v", err)
	}

	// Convert BGRA -> RGBA in place
	for i := 0; i < len(buf); i += 4 {
		buf[i], buf[i+2] = buf[i+2], buf[i]
		buf[i+3] = 255
	}
	img := &image.RGBA{
		Pix:    buf,
		Stride: disp.Width * 4,
		Rect:   image.Rect(0, 0, disp.Width, disp.Height),
	}
	if targetW > 0 && targetH > 0 && (targetW != disp.Width || targetH != disp.Height) {
		img = ScaleRGBA(img, targetW, targetH)
	}
	return img, disp, nil
}

func (b *windowsBackend) InjectMouse(pkt ipc.MousePacket, displayID string) error {
	disp := b.resolveDisplay(displayID)
	vx, _, _ := procGetSystemMetrics.Call(smXVirtualScreen)
	vy, _, _ := procGetSystemMetrics.Call(smYVirtualScreen)
	vw, _, _ := procGetSystemMetrics.Call(smCXVirtualScreen)
	vh, _, _ := procGetSystemMetrics.Call(smCYVirtualScreen)
	if vw == 0 {
		vw = uintptr(disp.Width)
	}
	if vh == 0 {
		vh = uintptr(disp.Height)
	}

	xn := math.Max(0, math.Min(1, float64(pkt.XNorm)))
	yn := math.Max(0, math.Min(1, float64(pkt.YNorm)))
	px := float64(disp.X) + xn*float64(disp.Width)
	py := float64(disp.Y) + yn*float64(disp.Height)

	absX := int32(math.Round((px - float64(int32(vx))) * 65535.0 / math.Max(1, float64(int32(vw)-1))))
	absY := int32(math.Round((py - float64(int32(vy))) * 65535.0 / math.Max(1, float64(int32(vh)-1))))

	var flags uint32 = mouseeventfAbsolute | mouseeventfVirtual | mouseeventfMove
	var mouseData uint32

	switch pkt.EventType {
	case ipc.MouseMove:
		// move only
	case ipc.MouseDown:
		switch pkt.Button {
		case ipc.MouseBtnRight:
			flags |= mouseeventfRightDown
		case ipc.MouseBtnMiddle:
			flags |= mouseeventfMiddleDown
		case ipc.MouseBtnBack:
			flags |= mouseeventfXDown
			mouseData = 1
		case ipc.MouseBtnForward:
			flags |= mouseeventfXDown
			mouseData = 2
		default:
			flags |= mouseeventfLeftDown
		}
	case ipc.MouseUp:
		switch pkt.Button {
		case ipc.MouseBtnRight:
			flags |= mouseeventfRightUp
		case ipc.MouseBtnMiddle:
			flags |= mouseeventfMiddleUp
		case ipc.MouseBtnBack:
			flags |= mouseeventfXUp
			mouseData = 1
		case ipc.MouseBtnForward:
			flags |= mouseeventfXUp
			mouseData = 2
		default:
			flags |= mouseeventfLeftUp
		}
	case ipc.MouseWheel:
		if pkt.DeltaY != 0 {
			sendMouseInput(absX, absY, uint32(int32(pkt.DeltaY*120)), flags|mouseeventfWheel)
		}
		if pkt.DeltaX != 0 {
			sendMouseInput(absX, absY, uint32(int32(pkt.DeltaX*120)), flags|mouseeventfHWheel)
		}
		return nil
	}
	sendMouseInput(absX, absY, mouseData, flags)
	return nil
}

func sendMouseInput(dx, dy int32, data, flags uint32) {
	var in winInput
	in.Type = inputMouse
	mi := mouseInput{Dx: dx, Dy: dy, MouseData: data, DwFlags: flags}
	*(*mouseInput)(unsafe.Pointer(&in.Raw[0])) = mi
	_, _, _ = procSendInput.Call(1, uintptr(unsafe.Pointer(&in)), unsafe.Sizeof(in))
}

func sendVK(vk uint16, down bool) {
	var in winInput
	in.Type = inputKeyboard
	var flags uint32
	if !down {
		flags |= keyeventfKeyUp
	}
	ki := keybdInput{WVk: vk, DwFlags: flags}
	*(*keybdInput)(unsafe.Pointer(&in.Raw[0])) = ki
	_, _, _ = procSendInput.Call(1, uintptr(unsafe.Pointer(&in)), unsafe.Sizeof(in))
}

func (b *windowsBackend) InjectKey(pkt ipc.KeyPacket) error {
	vk := mapKeyToVK(pkt.Code, pkt.Key)
	if vk == 0 {
		return nil
	}
	if pkt.Down {
		if (pkt.Modifiers & ipc.ModCtrl) != 0 {
			sendVK(0x11, true)
		}
		if (pkt.Modifiers & ipc.ModShift) != 0 {
			sendVK(0x10, true)
		}
		if (pkt.Modifiers & ipc.ModAlt) != 0 {
			sendVK(0x12, true)
		}
		if (pkt.Modifiers & ipc.ModMeta) != 0 {
			sendVK(0x5B, true)
		}
		sendVK(vk, true)
	} else {
		sendVK(vk, false)
		if (pkt.Modifiers & ipc.ModMeta) != 0 {
			sendVK(0x5B, false)
		}
		if (pkt.Modifiers & ipc.ModAlt) != 0 {
			sendVK(0x12, false)
		}
		if (pkt.Modifiers & ipc.ModShift) != 0 {
			sendVK(0x10, false)
		}
		if (pkt.Modifiers & ipc.ModCtrl) != 0 {
			sendVK(0x11, false)
		}
	}
	return nil
}

func (b *windowsBackend) InjectText(text string) error {
	units := utf16.Encode([]rune(text))
	for _, u := range units {
		var downIn, upIn winInput
		downIn.Type = inputKeyboard
		*(*keybdInput)(unsafe.Pointer(&downIn.Raw[0])) = keybdInput{WScan: u, DwFlags: keyeventfUnicode}
		upIn.Type = inputKeyboard
		*(*keybdInput)(unsafe.Pointer(&upIn.Raw[0])) = keybdInput{WScan: u, DwFlags: keyeventfUnicode | keyeventfKeyUp}
		pair := [2]winInput{downIn, upIn}
		_, _, _ = procSendInput.Call(2, uintptr(unsafe.Pointer(&pair[0])), unsafe.Sizeof(downIn))
	}
	return nil
}

func (b *windowsBackend) SetClipboard(text string) error {
	units := utf16.Encode([]rune(text))
	units = append(units, 0)
	byteLen := uintptr(len(units) * 2)

	ret, _, _ := procOpenClipboard.Call(0)
	if ret == 0 {
		return fmt.Errorf("OpenClipboard failed")
	}
	defer procCloseClipboard.Call()
	_, _, _ = procEmptyClipboard.Call()

	hMem, _, _ := procGlobalAlloc.Call(gmemMoveable, byteLen)
	if hMem == 0 {
		return fmt.Errorf("GlobalAlloc failed")
	}
	ptr, _, _ := procGlobalLock.Call(hMem)
	if ptr == 0 {
		return fmt.Errorf("GlobalLock failed")
	}
	dst := unsafe.Slice((*uint16)(unsafe.Pointer(ptr)), len(units))
	copy(dst, units)
	_, _, _ = procGlobalUnlock.Call(hMem)
	_, _, _ = procSetClipboardData.Call(cfUnicodeText, hMem)
	return nil
}

func mapKeyToVK(code, key string) uint16 {
	k := strings.ToLower(strings.TrimSpace(key))
	if k == "" {
		k = strings.ToLower(strings.TrimSpace(code))
	}
	if len(k) == 1 {
		ch := k[0]
		if ch >= 'a' && ch <= 'z' {
			return uint16('A' + (ch - 'a'))
		}
		if ch >= '0' && ch <= '9' {
			return uint16(ch)
		}
	}
	switch k {
	case "return", "enter":
		return 0x0D
	case "escape", "esc":
		return 0x1B
	case "backspace":
		return 0x08
	case "tab":
		return 0x09
	case "space", " ":
		return 0x20
	case "delete", "forwarddelete":
		return 0x2E
	case "left", "arrowleft":
		return 0x25
	case "up", "arrowup":
		return 0x26
	case "right", "arrowright":
		return 0x27
	case "down", "arrowdown":
		return 0x28
	case "home":
		return 0x24
	case "end":
		return 0x23
	case "pageup":
		return 0x21
	case "pagedown":
		return 0x22
	case "f1":
		return 0x70
	case "f2":
		return 0x71
	case "f3":
		return 0x72
	case "f4":
		return 0x73
	case "f5":
		return 0x74
	case "f6":
		return 0x75
	case "f7":
		return 0x76
	case "f8":
		return 0x77
	case "f9":
		return 0x78
	case "f10":
		return 0x79
	case "f11":
		return 0x7A
	case "f12":
		return 0x7B
	}
	c := strings.ToLower(strings.TrimSpace(code))
	if strings.HasPrefix(c, "key") && len(c) == 4 {
		return uint16(strings.ToUpper(c[3:4])[0])
	}
	if strings.HasPrefix(c, "digit") && len(c) == 6 {
		return uint16(c[5])
	}
	return 0
}
