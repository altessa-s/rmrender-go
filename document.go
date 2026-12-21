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
	"image"
	"io"
	"math"
	"unsafe"
)

// DocumentOptions says how a .rmdoc archive is opened.
type DocumentOptions struct {
	// ID names the document to open, for an archive that holds more than
	// one. Empty means the first document with a .content file, or else the
	// first document at all.
	ID string
	// IncludeUnlisted recovers the .rm files of a document whose .content
	// lists no pages, in name order. Deleted pages are never recovered.
	IncludeUnlisted bool
	// Limits bound opening; nil means [DefaultLimits].
	Limits *Limits
}

// PageInfo describes one listed page of a document.
type PageInfo struct {
	// ID is the page's identifier, the name of its .rm file.
	ID string
	// Template names the template the page is drawn on, empty for none.
	Template string
	// SourcePage is the page of the imported PDF drawn beneath, -1 for none
	// or for one the PDF does not have.
	SourcePage int
}

// Report counts what a document export did, and what it could not keep.
type Report struct {
	// DocumentPages is how many pages the document has, and RenderedPages
	// how many the PDF holds.
	DocumentPages, RenderedPages int
	// SkippedBlocks is how many blocks of the pages did not parse and were
	// left out.
	SkippedBlocks int
	// RefusedSources is how many pages name an imported PDF page the PDF
	// does not have.
	RefusedSources int
	// LinksPreserved and LinksDropped count the links of an imported PDF
	// a fresh export carried over and could not. The other modes keep the
	// original annotations whole and count none.
	LinksPreserved, LinksDropped int
	// UnreadablePages is how many pages did not parse and were drawn as
	// [Options.Unreadable] says.
	UnreadablePages int
}

// Document is a .rmdoc archive opened for drawing: its pages in order, their
// templates, attachments and imported PDF.
//
// A Document holds its archive in C memory until it is closed; it has no
// finalizer. Its calls take turns: a call made while another runs waits for
// it, until its context ends; a call that takes no context waits as long as
// it takes.
type Document struct {
	owner owner
	// c is read only by a call that has borrowed it from owner.
	c     *C.rmrgo_document
	id    string
	pages []PageInfo
	count int
}

// OpenDocument unpacks the .rmdoc archive data and opens the document in it.
// data is read during the call only. Each page is parsed when it is drawn.
func OpenDocument(data []byte, o *DocumentOptions) (*Document, error) {
	if o == nil {
		o = &DocumentOptions{}
	}
	if len(data) == 0 {
		return nil, errInvalid("empty archive")
	}
	limits, err := cLimits(o.Limits)
	if err != nil {
		return nil, err
	}
	var id *C.char
	if o.ID != "" {
		id, err = cText(o.ID, "document ID")
		if err != nil {
			return nil, err
		}
		defer freeText(id)
	}
	var out *C.rmrgo_document
	var cerr C.rmr_error
	status := C.rmrgo_document_open((*C.uint8_t)(unsafe.Pointer(&data[0])), C.size_t(len(data)),
		id, C.size_t(len(o.ID)), C.bool(o.IncludeUnlisted), &limits, &out, &cerr)
	if status != C.RMR_OK {
		return nil, cError(status, &cerr)
	}
	d := &Document{c: out, id: C.GoString(C.rmrgo_document_id(out))}
	liveDocuments.Add(1)
	d.owner.hold(func() {
		C.rmrgo_document_free(d.c)
		d.c = nil
		liveDocuments.Add(-1)
	})
	if d.count, err = goLength(C.rmrgo_document_count(out), "page count"); err != nil {
		d.owner.close()
		return nil, err
	}
	listed, err := goLength(C.rmrgo_document_listed(out), "page count")
	if err != nil {
		d.owner.close()
		return nil, err
	}
	sources := uint64(C.rmrgo_document_source_pages(out))
	d.pages = make([]PageInfo, listed)
	for i := range d.pages {
		p := C.rmrgo_document_page(out, C.size_t(i))
		info := PageInfo{SourcePage: -1}
		if p.id != nil {
			info.ID = C.GoString(p.id)
		}
		if p.template_name != nil {
			info.Template = C.GoString(p.template_name)
		}
		if p.has_source && uint64(p.source_page) < sources && uint64(p.source_page) <= math.MaxInt {
			info.SourcePage = int(p.source_page)
		}
		d.pages[i] = info
	}
	return d, nil
}

// ID answers the identifier of the open document.
func (d *Document) ID() string { return d.id }

// Len answers how many pages the document draws as: its listed pages, or
// the pages of its imported PDF when it lists none, or one blank sheet.
func (d *Document) Len() int { return d.count }

// Pages answers the listed pages, in order; none for a document that lists
// none.
func (d *Document) Pages() []PageInfo {
	return append([]PageInfo(nil), d.pages...)
}

// Close releases the document's C memory. It returns at once, even while a
// call is in flight, and from a callback of that call too: the memory is
// then released when that call finishes, after it has freed its results and
// released its callback state, so it may outlive Close. A closed Document
// makes a call fail with StatusInvalidArgument, a call that was waiting for
// its turn too; closing it again does nothing.
func (d *Document) Close() error {
	d.owner.close()
	return nil
}

// use runs f with the document borrowed, after the calls before it, unless
// the document is closed or ctx ends first. f takes the call's results from
// C before the document is given back, so that a Close made meanwhile
// releases the document only after them.
func (d *Document) use(ctx context.Context, f func(c *C.rmrgo_document) error) error {
	if err := d.owner.acquire(ctx, "document is closed"); err != nil {
		return err
	}
	defer d.owner.release()
	return f(d.c)
}

// index answers page i for C, refusing one out of range.
func (d *Document) index(i int) (C.size_t, error) {
	if i < 0 || i >= d.count {
		return 0, errInvalid("page index out of range")
	}
	return C.size_t(i), nil
}

// CheckPage reports whether page i parses: nil when it does, or when it has
// no .rm file to parse, as a page nobody wrote on has none. When its .rm
// file does not parse, it answers the error a call under [UnreadableStrict]
// fails with drawing it, whose cause is an *UnreadablePageError.
func (d *Document) CheckPage(i int) error {
	index, err := d.index(i)
	if err != nil {
		return err
	}
	return d.use(context.Background(), func(c *C.rmrgo_document) error {
		if i >= len(d.pages) {
			return nil
		}
		var unreadable C.rmr_status
		var cerr C.rmr_error
		if status := C.rmrgo_document_check(c, index, &unreadable, &cerr); status != C.RMR_OK {
			return cError(status, &cerr)
		}
		if unreadable == C.RMR_OK {
			return nil
		}
		e := cError(unreadable, &cerr)
		e.Err = &UnreadablePageError{Page: i, ID: d.pages[i].ID}
		return e
	})
}

// explain gives err, the failure of call c made with o, the page it failed
// on as its cause, when it failed under UnreadableStrict on a page that does
// not parse: the last such page c was told of, which the failure indexes.
func (d *Document) explain(err error, o *Options, c *call) error {
	var e *Error
	if (o != nil && o.Unreadable != UnreadableStrict) || c.unreadableCount == 0 ||
		!errors.As(err, &e) || e.Err != nil {
		return err
	}
	page := c.lastUnreadable
	if e.Index != page {
		return err
	}
	cause := &UnreadablePageError{Page: page}
	if page < len(d.pages) {
		cause.ID = d.pages[page].ID
	}
	e.Err = cause
	return err
}

// PageImage draws page i as the document's PDF lays it out, at scale pixels
// per .rm unit, with its template, attachments and, beneath, its page of the
// imported PDF.
func (d *Document) PageImage(ctx context.Context, i int, scale float64, o *Options) (*image.RGBA, error) {
	index, err := d.index(i)
	if err != nil {
		return nil, err
	}
	background := cColor(o.background())
	var img *image.RGBA
	told := &call{}
	err = d.use(ctx, func(c *C.rmrgo_document) error {
		var out C.rmr_bitmap
		err := renderCall(ctx, o, told, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_bitmap(r, c, index, C.double(scale), background, &out, cerr)
		})
		if err != nil {
			return d.explain(err, o, told)
		}
		img, err = takeBitmap(&out)
		return err
	})
	if err != nil {
		return nil, err
	}
	return img, nil
}

// PagePNG is [Document.PageImage], encoded as PNG.
func (d *Document) PagePNG(ctx context.Context, i int, scale float64, o *Options) ([]byte, error) {
	img, err := d.PageImage(ctx, i, scale, o)
	if err != nil {
		return nil, err
	}
	return encodePNG(img)
}

// PageJPEG is [Document.PageImage], flattened onto o.Background, or white
// without one, and encoded as JPEG at quality 1 to 100; 0 means
// [DefaultJPEGQuality].
func (d *Document) PageJPEG(ctx context.Context, i int, scale float64, quality int, o *Options) ([]byte, error) {
	if err := checkJPEGQuality(quality); err != nil {
		return nil, err
	}
	img, err := d.PageImage(ctx, i, scale, o.opaque())
	if err != nil {
		return nil, err
	}
	return encodeJPEG(img, quality)
}

// PageSVG draws page i as a standalone SVG document, the page [Document.SVG]
// holds at i: on the sheet of the document's PDF, with typed text as glyph
// outlines and, beneath the marks, its page of the imported PDF rasterized
// at o.PDFRasterDPI and embedded as a PNG.
func (d *Document) PageSVG(ctx context.Context, i int, o *Options) ([]byte, error) {
	index, err := d.index(i)
	if err != nil {
		return nil, err
	}
	var svg []byte
	told := &call{}
	err = d.use(ctx, func(c *C.rmrgo_document) error {
		var out C.rmr_buffer
		defer C.rmr_buffer_free(&out)
		err := renderCall(ctx, o, told, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_page_svg(r, c, index, &out, cerr)
		})
		if err != nil {
			return d.explain(err, o, told)
		}
		svg, err = bufferBytes(&out)
		return err
	})
	if err != nil {
		return nil, err
	}
	return svg, nil
}

// SVG draws the whole document as SVG, one standalone document per page,
// in order, as [Document.PageSVG] draws each: notebook pages on o.Paper,
// imported pages at their own size with the PDF page rasterized beneath the
// marks. Crop boxes, links and the outline of an imported PDF are not kept.
// o.MaximumPages caps the pages, and o.Limits.MaximumPDFBytes bounds the
// bytes of all of them together. What was recovered from is counted in the
// report, as for [Document.PDF].
func (d *Document) SVG(ctx context.Context, o *Options) ([][]byte, Report, error) {
	maximum, err := o.maximumPages()
	if err != nil {
		return nil, Report{}, err
	}
	var pages [][]byte
	var cr C.rmr_document_report
	told := &call{}
	err = d.use(ctx, func(c *C.rmrgo_document) error {
		var out C.rmr_svg_pages
		// The last progress callback can exit after C has produced its result.
		defer C.rmr_svg_pages_free(&out)
		err := renderCall(ctx, o, told, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_svg(r, c, C.size_t(maximum), &out, &cr, cerr)
		})
		if err != nil {
			return d.explain(err, o, told)
		}
		pages, err = svgPageBytes(&out)
		return err
	})
	if err != nil {
		return nil, Report{}, err
	}
	report, err := reportOf(&cr, told)
	if err != nil {
		return nil, Report{}, err
	}
	return pages, report, nil
}

// PageMarks answers the highlights of page i, in boxes that are fractions of
// the page as the document's PDF lays it out. The page's ID names it.
func (d *Document) PageMarks(i int, o *Options) (*Marks, error) {
	index, err := d.index(i)
	if err != nil {
		return nil, err
	}
	var marks *Marks
	told := &call{}
	err = d.use(context.Background(), func(c *C.rmrgo_document) error {
		var out *C.rmr_page_marks
		err := renderCall(context.Background(), o, told, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_marks(r, c, index, &out, cerr)
		})
		if err != nil {
			return d.explain(err, o, told)
		}
		defer C.rmr_page_marks_free(out)
		marks, err = marksOf(C.rmr_page_marks_view(out))
		return err
	})
	if err != nil {
		return nil, err
	}
	return marks, nil
}

// PDF draws the whole document as one PDF, in the given mode: notebook pages
// on o.Paper, imported pages at their own size. A page that does not parse
// is drawn, or fails the call, as o.Unreadable says; what was recovered from
// is counted in the report.
func (d *Document) PDF(ctx context.Context, mode PDFMode, o *Options) ([]byte, Report, error) {
	var report Report
	cmode, err := mode.c()
	if err != nil {
		return nil, report, err
	}
	maximum, err := o.maximumPages()
	if err != nil {
		return nil, report, err
	}
	var pdf []byte
	var cr C.rmr_document_report
	told := &call{}
	err = d.use(ctx, func(c *C.rmrgo_document) error {
		var out C.rmr_buffer
		// The last progress callback can exit after C has produced its result.
		defer C.rmr_buffer_free(&out)
		err := renderCall(ctx, o, told, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_pdf(r, c, cmode, C.size_t(maximum), &out, &cr, cerr)
		})
		if err != nil {
			return d.explain(err, o, told)
		}
		pdf, err = bufferBytes(&out)
		return err
	})
	if err != nil {
		return nil, report, err
	}
	if report, err = reportOf(&cr, told); err != nil {
		return nil, Report{}, err
	}
	return pdf, report, nil
}

// WritePDF is [Document.PDF] writing the file to w as it is produced instead
// of answering it whole: the same bytes, in order, so that the file need not
// fit in memory. The export gathers what it has finished and hands it on
// about 4 MiB at a time, and w is never handed more than 4 MiB at once: a
// file smaller than that reaches w in one piece, when the export ends, and a
// larger one in pieces of about 4 MiB as its pages are drawn, a 30 MB file
// in eight. A preserving export writes the imported PDF and then its update,
// and a recomposed one its final rewrite, each holding what the
// [Document.PDF] of its mode holds before that. o.Limits.MaximumPDFBytes
// still bounds the file: raise it for files past its default.
//
// ctx is checked while pages are drawn. Once the last of them is, the export
// goes on writing whatever ctx does: a context that ends while w receives
// the end of the file still leaves w with the whole file, and WritePDF
// answers no error.
//
// w's failure stops the export with StatusBackend, the message "PDF output
// write failed" and w's error as the cause; w is not called again. On any
// other failure, cancellation included, w has received part of a file, which
// the caller discards. w runs on a separate goroutine, synchronously with
// this call only. A panic or runtime.Goexit in w stops C and is raised again
// on the calling goroutine after the handle is deleted, lent bytes dropped
// and their pins released. The worker does not inherit goroutine-bound state
// such as LockOSThread.
//
// w may close this Document, the Fonts of this call, or any other, and may
// draw another document, or a lone page, without the Fonts of this call. It
// must not draw this document, nor with this call's Fonts: such a call waits
// for this one, which waits for w, so it ends only when its own context does,
// with that context's error, and one that takes no context, such as
// [Document.CheckPage], only when what it waits for is closed.
func (d *Document) WritePDF(ctx context.Context, w io.Writer, mode PDFMode, o *Options) (Report, error) {
	if w == nil {
		return Report{}, errInvalid("nil writer")
	}
	cmode, err := mode.c()
	if err != nil {
		return Report{}, err
	}
	maximum, err := o.maximumPages()
	if err != nil {
		return Report{}, err
	}
	var cr C.rmr_document_report
	c := &call{out: &output{w: w}}
	err = d.use(ctx, func(doc *C.rmrgo_document) error {
		err := renderCall(ctx, o, c, func(r *C.rmrgo_request, cerr *C.rmr_error) C.rmr_status {
			return C.rmrgo_document_pdf_write(r, doc, cmode, C.size_t(maximum), &cr, cerr)
		})
		return d.explain(err, o, c)
	})
	if err != nil {
		return Report{}, err
	}
	return reportOf(&cr, c)
}

// c answers the mode for C, refusing one this package does not name.
func (mode PDFMode) c() (C.uint32_t, error) {
	switch mode {
	case PDFFresh:
		return C.RMRGO_PDF_FRESH, nil
	case PDFPreserving:
		return C.RMRGO_PDF_PRESERVING, nil
	case PDFRecomposed:
		return C.RMRGO_PDF_RECOMPOSED, nil
	}
	return 0, errInvalid("unknown PDF mode")
}

// maximumPages answers the page cap of a document export, zero for all.
func (o *Options) maximumPages() (int, error) {
	if o == nil {
		return 0, nil
	}
	if o.MaximumPages < 0 {
		return 0, errInvalid("negative page maximum")
	}
	return o.MaximumPages, nil
}

// reportOf answers the C library's report of a document export, and the
// unreadable pages call c was told of.
func reportOf(cr *C.rmr_document_report, c *call) (Report, error) {
	report := Report{UnreadablePages: c.unreadableCount}
	for _, f := range []struct {
		to   *int
		from C.size_t
	}{
		{&report.DocumentPages, cr.document_pages},
		{&report.RenderedPages, cr.rendered_pages},
		{&report.SkippedBlocks, cr.skipped_blocks},
		{&report.RefusedSources, cr.refused_sources},
		{&report.LinksPreserved, cr.pdf.links_preserved},
		{&report.LinksDropped, cr.pdf.links_dropped},
	} {
		var err error
		if *f.to, err = goLength(f.from, "report count"); err != nil {
			return Report{}, err
		}
	}
	return report, nil
}
