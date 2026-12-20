// Copyright 2026 ALTESSA SOLUTIONS INC.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

package rmrender_test

import (
	"bytes"
	"context"
	"io/fs"
	"runtime"
	"testing"
	"weak"

	"github.com/altessa-s/rmrender-go"
)

// measuredTemplates is a template file system that hands out fresh copies of its data and tracks
// them weakly.
type measuredTemplates struct {
	fs.FS
	data  []byte
	reads []weak.Pointer[byte]
}

// ReadFile returns a fresh copy of the data and remembers it by a weak pointer.
func (m *measuredTemplates) ReadFile(string) ([]byte, error) {
	data := bytes.Clone(m.data)
	m.reads = append(m.reads, weak.Make(&data[0]))

	return data, nil
}

// Count reachable input buffers while the export still owns its callbacks.
// Each read returns a fresh, separately collectible 64 KiB template.
func BenchmarkTemplateRetention(b *testing.B) {
	original, err := fs.ReadFile(rmrender.BundledTemplates(), "P Grid small.template")
	if err != nil {
		b.Fatal(err)
	}

	files := &measuredTemplates{
		FS:   rmrender.BundledTemplates(),
		data: append(original, bytes.Repeat([]byte(" "), 65536-len(original))...),
	}
	d := openDocument(b, notebook(b, "Grid", make([][]byte, 24)...))
	o := &rmrender.Options{Templates: rmrender.NewTemplates(files)}
	o.Progress = func(done, total int) {
		if done != total {
			return
		}

		runtime.GC()

		live := 0

		for _, p := range files.reads {
			if p.Value() != nil {
				live++
			}
		}

		b.ReportMetric(float64(live), "live-inputs/export")
	}

	for b.Loop() {
		files.reads = nil

		if _, _, err := d.SVG(context.Background(), o); err != nil {
			b.Fatal(err)
		}
	}
}
