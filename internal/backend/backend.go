package backend

import (
	"bytes"
	"image"
	"image/png"

	"github.com/nex-harness/nex-display/internal/ipc"
)

// Backend encapsulates OS-specific display discovery, screen capture, and input injection.
type Backend interface {
	Name() string
	Displays() []ipc.DisplayInfo
	HasGPU() bool
	Permissions() (screenCapture bool, inputInjection bool)
	CaptureRGBA(displayID string, targetW, targetH int) (*image.RGBA, ipc.DisplayInfo, error)
	InjectMouse(pkt ipc.MousePacket, displayID string) error
	InjectKey(pkt ipc.KeyPacket) error
	InjectText(text string) error
	SetClipboard(text string) error
}

// EncodePNG converts an RGBA image to lossless PNG bytes, optionally downscaling to maxW/maxH.
func EncodePNG(img *image.RGBA, maxW, maxH int) ([]byte, int, int, error) {
	if img == nil {
		return nil, 0, 0, nil
	}
	src := img
	sw, sh := src.Bounds().Dx(), src.Bounds().Dy()
	if (maxW > 0 && sw > maxW) || (maxH > 0 && sh > maxH) {
		rw := 1.0
		rh := 1.0
		if maxW > 0 {
			rw = float64(maxW) / float64(sw)
		}
		if maxH > 0 {
			rh = float64(maxH) / float64(sh)
		}
		ratio := rw
		if rh < ratio {
			ratio = rh
		}
		nw := max(1, int(float64(sw)*ratio))
		nh := max(1, int(float64(sh)*ratio))
		src = ScaleRGBA(src, nw, nh)
		sw, sh = nw, nh
	}
	var out bytes.Buffer
	if err := png.Encode(&out, src); err != nil {
		return nil, 0, 0, err
	}
	return out.Bytes(), sw, sh, nil
}

// ScaleRGBA performs fast bilinear resizing of an image.RGBA in pure Go.
func ScaleRGBA(src *image.RGBA, dstW, dstH int) *image.RGBA {
	sw, sh := src.Bounds().Dx(), src.Bounds().Dy()
	if sw == dstW && sh == dstH {
		return src
	}
	dst := image.NewRGBA(image.Rect(0, 0, dstW, dstH))
	xRatio := float64(sw) / float64(dstW)
	yRatio := float64(sh) / float64(dstH)
	for y := 0; y < dstH; y++ {
		sy := int(float64(y) * yRatio)
		if sy >= sh {
			sy = sh - 1
		}
		srcRow := sy * src.Stride
		dstRow := y * dst.Stride
		for x := 0; x < dstW; x++ {
			sx := int(float64(x) * xRatio)
			if sx >= sw {
				sx = sw - 1
			}
			si := srcRow + sx*4
			di := dstRow + x*4
			dst.Pix[di+0] = src.Pix[si+0]
			dst.Pix[di+1] = src.Pix[si+1]
			dst.Pix[di+2] = src.Pix[si+2]
			dst.Pix[di+3] = src.Pix[si+3]
		}
	}
	return dst
}
