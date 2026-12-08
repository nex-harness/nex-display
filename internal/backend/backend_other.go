//go:build !windows && !linux

package backend

import (
	"fmt"
	"image"
	"image/color"

	"github.com/nex-harness/nex-display/internal/ipc"
)

type stubBackend struct{}

func New() Backend { return &stubBackend{} }

func (b *stubBackend) Name() string            { return "stub" }
func (b *stubBackend) HasGPU() bool            { return false }
func (b *stubBackend) Permissions() (bool, bool) { return true, true }
func (b *stubBackend) Displays() []ipc.DisplayInfo {
	return []ipc.DisplayInfo{{ID: "1", Name: "Virtual", Width: 1280, Height: 720, ScaleFactor: 1.0, Primary: true}}
}
func (b *stubBackend) CaptureRGBA(displayID string, targetW, targetH int) (*image.RGBA, ipc.DisplayInfo, error) {
	d := b.Displays()[0]
	w, h := d.Width, d.Height
	if targetW > 0 && targetH > 0 {
		w, h = targetW, targetH
	}
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.SetRGBA(x, y, color.RGBA{R: 24, G: 28, B: 36, A: 255})
		}
	}
	return img, d, nil
}
func (b *stubBackend) InjectMouse(ipc.MousePacket, string) error { return nil }
func (b *stubBackend) InjectKey(ipc.KeyPacket) error             { return nil }
func (b *stubBackend) InjectText(string) error                   { return nil }
func (b *stubBackend) SetClipboard(string) error                 { return nil }

var _ = fmt.Sprintf
