// Copyright 2026 ALTESSA SOLUTIONS INC.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

package rmrender

/*
#include "bridge.h"
*/
import "C"

import (
	"bytes"
	"context"
	"image"
	"image/jpeg"
	"image/png"
	"unsafe"
)

// cancelled answers the error of a context that ended before or during a
// call.
func cancelled(ctx context.Context) error {
	return &Error{Status: StatusCancelled, Message: "context ended", Err: context.Cause(ctx)}
}

// live answers the error of a context that has ended, nil for one that has
// not or for none.
func live(ctx context.Context) error {
	if ctx != nil && ctx.Err() != nil {
		return cancelled(ctx)
	}
	return nil
}

// watchFlag takes ownership of a newly allocated C flag. An allocation
// failure must reach the caller before it starts a render it cannot stop.
func watchFlag(ctx context.Context, flag unsafe.Pointer) (func(), error) {
	if flag == nil {
		return nil, &Error{Status: StatusOutOfMemory, Message: "cancellation flag allocation failed"}
	}
	raised := make(chan struct{})
	stop := context.AfterFunc(ctx, func() {
		C.rmrgo_flag_raise(flag)
		close(raised)
	})
	return func() {
		if !stop() {
			// Raising has begun: the flag is freed only after it.
			<-raised
		}
		C.rmrgo_flag_free(flag)
	}, nil
}

// render makes one call into C for o: with o's fonts borrowed and in the
// request, the callbacks reading o's templates and images, and ctx able to
// end the wait for the fonts' turn and to cancel the drawing.
func render(ctx context.Context, o *Options, f func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status) error {
	return renderCall(ctx, o, &call{}, f)
}

// renderCall is render with the callbacks' state c, which may already say
// where output goes.
func renderCall(ctx context.Context, o *Options, c *call, f func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status) error {
	if ctx == nil {
		ctx = context.Background()
	}
	if err := live(ctx); err != nil {
		return err
	}
	r, err := o.request()
	if err != nil {
		return err
	}
	if o != nil {
		c.templates = o.Templates
		c.images = o.Images
		if o.Fonts != nil {
			// Given back after c.run has released the callback state, so a
			// Close made meanwhile, from a callback too, frees the fonts only
			// once C has done with them.
			if err := o.Fonts.owner.acquire(ctx, "fonts are closed"); err != nil {
				return err
			}
			defer o.Fonts.owner.release()
			r.fonts = o.Fonts.c
		}
	}
	if ctx.Done() != nil || bool(r.progress) {
		r.cancel = C.rmrgo_flag_new()
		stop, err := watchFlag(ctx, r.cancel)
		if err != nil {
			return err
		}
		defer stop()
	}

	c.cancel = r.cancel
	c.ctx = ctx
	if o != nil {
		c.progress = o.Progress
	}
	var cerr C.rmr_error
	status := c.run(func(handle C.uintptr_t) C.rmr_status {
		r.handle = handle
		return f(&r, &cerr)
	})
	if status == C.RMR_ERR_CANCELLED && ctx.Err() != nil {
		e := cError(status, &cerr)
		e.Err = context.Cause(ctx)
		return e
	}
	return c.errorOf(status, &cerr)
}

// DefaultJPEGQuality is the JPEG quality of a quality of 0, that of
// [image/jpeg].
const DefaultJPEGQuality = jpeg.DefaultQuality

// checkJPEGQuality refuses a JPEG quality outside 0 to 100.
func checkJPEGQuality(quality int) error {
	if quality < 0 || quality > 100 {
		return errInvalid("JPEG quality must be 1 to 100, or 0 for the default")
	}
	return nil
}

// encodeJPEG answers img as JPEG bytes at quality, 0 for the default. JPEG
// has no transparency, so what is left of it is composited onto white:
// img is premultiplied, and drawing it over white adds the white its alpha
// lets through.
func encodeJPEG(img *image.RGBA, quality int) ([]byte, error) {
	if quality == 0 {
		quality = DefaultJPEGQuality
	}
	for i := 0; i+3 < len(img.Pix); i += 4 {
		if a := img.Pix[i+3]; a != 0xff {
			through := 0xff - a
			img.Pix[i] += through
			img.Pix[i+1] += through
			img.Pix[i+2] += through
			img.Pix[i+3] = 0xff
		}
	}
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, &jpeg.Options{Quality: quality}); err != nil {
		return nil, err
	}
	return b.Bytes(), nil
}

// encodePNG answers img as PNG bytes.
func encodePNG(img image.Image) ([]byte, error) {
	var b bytes.Buffer
	if err := png.Encode(&b, img); err != nil {
		return nil, err
	}
	return b.Bytes(), nil
}
