// Copyright 2026 ALTESSA SOLUTIONS INC.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

package rmrender

/*
#include "bridge.h"
*/
import "C"

import (
	"context"
	"errors"
	"io"
	"io/fs"
	"math"
	"runtime"
	"runtime/cgo"
	"strings"
	"sync/atomic"
	"unsafe"
)

// call is what one call into C hands its callbacks, through a cgo.Handle:
// where fonts, templates and page images are read from, and where an export
// writes its file. Caller code runs on a helper goroutine, one callback
// at a time. Fields it writes are read only after the wait, so they need no
// lock.
type call struct {
	fonts     fs.FS
	templates *Templates
	images    fs.FS
	progress  func(completed, total int)
	ctx       context.Context
	// cancel stops C after a progress callback returns abnormally or ends
	// ctx, even for a context without a deadline or cancellation channel.
	cancel unsafe.Pointer

	// Both backends consume a font or template before requesting the next
	// one. Image views can coexist while a page plan is being built.
	resourcePin runtime.Pinner
	imagePins   runtime.Pinner

	// out receives the file of an export written as it is produced.
	out *output

	// Reports need the count. A strict error needs the last page's index.
	unreadableCount int
	lastUnreadable  int

	// err is what the first failed callback failed with.
	err error
	// panicked and panicValue keep a callback's panic, recovered before it
	// can unwind through C and raised again once C has returned.
	panicked   bool
	panicValue any
	// exited keeps Goexit until the same cleanup has run.
	exited    bool
	callbacks callbackRunner
}

// liveHandles counts calls whose callback state has not yet been released.
var liveHandles atomic.Int64

// nativeProgressReports includes reports suppressed after a callback fails,
// so tests can distinguish stopping C from just stopping caller code.
var nativeProgressReports atomic.Int64

// fail records the first failure of a callback.
func (c *call) fail(err error) {
	if c.err == nil && !c.panicked && !c.exited {
		c.err = err
	}
}

// invoke keeps a callback's panic or exit until C has stopped and released
// its memory. Only the caller's code runs on the helper goroutine.
func (c *call) invoke(fn func()) bool {
	if c.panicked || c.exited {
		return false
	}

	result := c.callbacks.run(fn)
	c.panicked = result.panicked
	c.panicValue = result.panicValue
	// A panic(nil) under GODEBUG=panicnil=1 recovers as nil, so only the
	// runner's own flag tells it from runtime.Goexit.
	c.exited = !result.returned && !result.panicked

	// A callback that ended the call's context stops C at once, without
	// waiting for context.AfterFunc to be scheduled.
	if c.ctx != nil && c.cancel != nil && c.ctx.Err() != nil {
		C.rmrgo_flag_raise(c.cancel)
	}

	return result.returned
}

// run calls C with a handle to c, deleting the handle and unpinning what was
// lent afterwards, and raising any panic or exit of a callback.
func (c *call) run(f func(handle C.uintptr_t) C.rmr_status) C.rmr_status {
	liveHandles.Add(1)
	h := cgo.NewHandle(c)
	status := f(C.uintptr_t(h))
	h.Delete()
	c.resourcePin.Unpin()
	c.imagePins.Unpin()
	c.callbacks.stop()
	liveHandles.Add(-1)
	if c.panicked {
		panic(c.panicValue)
	}
	if c.exited {
		runtime.Goexit()
	}
	return status
}

// errorOf turns a C status into a Go error, nil for success, with the
// failure of a callback as its cause.
func (c *call) errorOf(status C.rmr_status, cerr *C.rmr_error) error {
	if status == C.RMR_OK {
		return nil
	}
	e := cError(status, cerr)
	e.Err = c.err
	return e
}

// read answers the file name of fsys, nil when it is not there.
func (c *call) read(fsys fs.FS, name string) ([]byte, error) {
	if fsys == nil || !fs.ValidPath(name) {
		return nil, nil
	}
	var data []byte
	var err error
	missing := false
	if !c.invoke(func() {
		data, err = fs.ReadFile(fsys, name)
		missing = errors.Is(err, fs.ErrNotExist)
	}) {
		return nil, nil
	}
	if missing {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	// A successful ReadFile can return a nil slice for an empty file.
	if data == nil {
		return []byte{}, nil
	}
	return data, nil
}

// resourceName answers a name a template or image is looked up by, false
// for one that could reach outside the directory it is looked up in.
func resourceName(p *C.char, length C.size_t) (string, bool) {
	name, err := goText(p, length, "name")
	if err != nil || name == "" || name[0] == '.' || strings.ContainsAny(name, "/\\\x00") {
		return "", false
	}
	return name, true
}

// rmrgoFont resolves a bundled font by its resource name, without the .ttf
// extension. A missing font answers unsupported, as the library asks.
//
//export rmrgoFont
func rmrgoFont(handle C.uintptr_t, name *C.char, out *C.rmr_asset_view) (status C.rmr_status) {
	c := cgo.Handle(handle).Value().(*call)
	c.resourcePin.Unpin()
	data, err := c.read(c.fonts, C.GoString(name)+".ttf")
	if c.panicked || c.exited {
		return C.RMR_ERR_BACKEND
	}
	if err != nil {
		c.fail(err)
		return C.RMR_ERR_BACKEND
	}
	if data == nil {
		return C.RMR_ERR_UNSUPPORTED
	}
	if len(data) == 0 {
		return C.RMR_ERR_BACKEND
	}
	*out = assetView(&c.resourcePin, data)
	return C.RMR_OK
}

// rmrgoTemplate resolves a page template by name: the first layer of the
// call's Templates that holds name.template. None holding it leaves the page
// without a template.
//
//export rmrgoTemplate
func rmrgoTemplate(handle C.uintptr_t, name *C.char, length C.size_t, out *C.rmr_asset_view) (status C.rmr_status) {
	c := cgo.Handle(handle).Value().(*call)
	*out = C.rmr_asset_view{}
	n, ok := resourceName(name, length)
	if !ok {
		return C.RMR_ERR_INVALID_ARGUMENT
	}
	c.resourcePin.Unpin()
	filename := n + ".template"
	for _, layer := range c.templates.layers() {
		data, err := c.read(layer, filename)
		if c.panicked || c.exited {
			return C.RMR_ERR_BACKEND
		}
		if err != nil {
			c.fail(err)
			return C.RMR_ERR_BACKEND
		}
		if data != nil {
			if len(data) == 0 {
				return C.RMR_ERR_INVALID_ARGUMENT
			}
			*out = assetView(&c.resourcePin, data)
			return C.RMR_OK
		}
	}
	return C.RMR_OK
}

// outputPiece is the most an export's writer is handed at once.
const outputPiece = 4 << 20

// output is where an export writes its file: w, through a buffer of Go
// memory each piece C hands over is copied into, at most outputPiece bytes
// at a time, so that w never sees C memory and nothing holds the whole file.
type output struct {
	w      io.Writer
	buffer []byte
}

// write passes C's bytes p on to w, failing as w fails, or with
// [io.ErrShortWrite] when w takes less than it is given without saying why.
// An abnormal return is kept by invoke and checked before answering C.
func (o *output) write(p []byte, invoke func(func()) bool) error {
	for len(p) > 0 {
		n := min(len(p), outputPiece)
		if len(o.buffer) < n {
			o.buffer = make([]byte, n)
		}
		copy(o.buffer, p[:n])
		var written int
		var err error
		if !invoke(func() { written, err = o.w.Write(o.buffer[:n]) }) {
			return nil
		}
		if err != nil {
			return err
		}
		if written != n {
			return io.ErrShortWrite
		}
		p = p[n:]
	}
	return nil
}

// rmrgoWrite hands the next size bytes of an export's file to its writer.
// The writer's failure stops the export.
//
//export rmrgoWrite
func rmrgoWrite(handle C.uintptr_t, bytes *C.uint8_t, size C.size_t) (status C.rmr_status) {
	c := cgo.Handle(handle).Value().(*call)
	if c.out == nil {
		return C.RMR_ERR_INVALID_ARGUMENT
	}
	n, err := goLength(size, "output")
	if err != nil {
		c.fail(err)
		return C.RMR_ERR_OUT_OF_MEMORY
	}
	if err := c.out.write(unsafe.Slice((*byte)(unsafe.Pointer(bytes)), n), c.invoke); err != nil {
		c.fail(err)
		return C.RMR_ERR_BACKEND
	}
	if c.panicked || c.exited {
		return C.RMR_ERR_BACKEND
	}
	return C.RMR_OK
}

// rmrgoUnreadable is told of a page of a document whose .rm file does not
// parse, before the call draws it as Options.Unreadable says or fails with
// it.
//
//export rmrgoUnreadable
func rmrgoUnreadable(handle C.uintptr_t, page C.size_t, _ C.rmr_status) {
	c := cgo.Handle(handle).Value().(*call)
	if uint64(page) <= uint64(math.MaxInt) {
		c.unreadableCount++
		c.lastUnreadable = int(page)
	}
}

// rmrgoProgress reports a settled document page through the callback worker.
//
//export rmrgoProgress
func rmrgoProgress(handle C.uintptr_t, completed, total C.size_t) {
	nativeProgressReports.Add(1)
	c := cgo.Handle(handle).Value().(*call)
	if c.progress != nil {
		returned := c.invoke(func() { c.progress(int(completed), int(total)) })
		// invoke has already raised the flag for a callback that ended the
		// context; a callback that panicked or exited stops C the same way,
		// since C may settle more pages at once.
		if !returned && c.cancel != nil {
			C.rmrgo_flag_raise(c.cancel)
		}
	}
}

// rmrgoImage resolves an image a lone page places, by its file name. A
// missing image keeps its place in the drawing order and paints nothing.
//
//export rmrgoImage
func rmrgoImage(handle C.uintptr_t, name *C.char, length C.size_t, out *C.rmr_asset_view) (status C.rmr_status) {
	c := cgo.Handle(handle).Value().(*call)
	*out = C.rmr_asset_view{}
	n, ok := resourceName(name, length)
	if !ok {
		return C.RMR_OK
	}
	data, err := c.read(c.images, n)
	if c.panicked || c.exited {
		return C.RMR_ERR_BACKEND
	}
	if err != nil {
		c.fail(err)
		return C.RMR_ERR_BACKEND
	}
	if data != nil && len(data) == 0 {
		return C.RMR_ERR_BACKEND
	}
	*out = assetView(&c.imagePins, data)
	return C.RMR_OK
}

// callbackRunner reuses one goroutine for a call's reads, output and progress callbacks.
// Waiting for each answer keeps caller code synchronous without allowing it
// to unwind a C frame. An abnormal answer ends the worker as well.
type callbackRunner struct {
	// jobs carries each callback to the runner's goroutine; closing it ends
	// the goroutine.
	jobs chan func()
	// answers carries back how each callback ended.
	answers chan callbackResult
	// stopped is closed once the runner's goroutine has finished.
	stopped chan struct{}
}

// callbackResult is how one callback ended: whether it returned, whether it panicked, and the
// value it panicked with.
type callbackResult struct {
	// returned is true when the callback returned normally.
	returned bool
	// panicked is true when it panicked, even with a nil value under
	// GODEBUG=panicnil=1. Neither flag set means runtime.Goexit.
	panicked bool
	// panicValue is what it panicked with.
	panicValue any
}

// run runs fn on the runner's goroutine, starting it on first use, and returns how fn ended.
func (r *callbackRunner) run(fn func()) callbackResult {
	if r.jobs == nil {
		r.jobs = make(chan func())
		r.answers = make(chan callbackResult)

		r.stopped = make(chan struct{})
		go func() {
			defer close(r.stopped)

			var failure callbackResult

			finished := false
			defer func() {
				if !finished {
					r.answers <- failure
				}
			}()

			func() {
				defer func() { failure.panicValue = recover() }()

				for fn := range r.jobs {
					fn()
					fn = nil //nolint:ineffassign // Release borrowed captures before answering.

					r.answers <- callbackResult{returned: true}
				}

				finished = true
			}()
			// Recovery resumes here even for panic(nil). Goexit skips this line.
			failure.panicked = !finished
		}()
	}

	r.jobs <- fn

	return <-r.answers
}

// stop ends the runner's goroutine and waits for it to finish.
func (r *callbackRunner) stop() {
	if r.jobs != nil {
		close(r.jobs)
		<-r.stopped
	}
}
