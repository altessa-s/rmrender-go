// Copyright 2026 ALTESSA SOLUTIONS INC.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

package rmrender_test

import (
	"bytes"
	"os"
	"regexp"
	"strings"
	"testing"
)

// Every Go snippet of the README, but the import line, is the body of an
// Example: the README shows only code that compiles and runs.
func TestReadmeSnippetsAreExamples(t *testing.T) {
	readme, err := os.ReadFile("README.md")
	if err != nil {
		t.Fatal(err)
	}

	examples, err := os.ReadFile("example_test.go")
	if err != nil {
		t.Fatal(err)
	}
	// A checkout with core.autocrlf (the default of Git for Windows) has
	// CRLF line endings, which .gitattributes asks it not to make.
	readme = bytes.ReplaceAll(readme, []byte("\r\n"), []byte("\n"))
	examples = bytes.ReplaceAll(examples, []byte("\r\n"), []byte("\n"))
	bodies := map[string]bool{}

	for _, m := range regexp.MustCompile(`(?s)\nfunc Example\w*\(\) \{\n(.*?)\n\}\n`).FindAllSubmatch(examples, -1) {
		var lines []string

		for _, line := range strings.Split(string(m[1]), "\n") {
			if strings.HasPrefix(strings.TrimSpace(line), "// Output") {
				break
			}

			lines = append(lines, strings.TrimPrefix(line, "\t"))
		}

		bodies[withoutBlankLines(strings.Join(lines, "\n"))] = true
	}

	snippets := regexp.MustCompile("(?s)```go\n(.*?)```").FindAllSubmatch(readme, -1)
	checked := 0

	for _, m := range snippets {
		snippet := withoutBlankLines(string(m[1]))
		if strings.HasPrefix(snippet, "import") {
			continue
		}

		checked++

		if !bodies[snippet] {
			t.Errorf("README snippet is not the body of an Example:\n%s", snippet)
		}
	}

	if checked == 0 {
		t.Errorf("no README snippet was checked")
	}
}

// withoutBlankLines trims s and drops its empty lines, so that the blank lines
// the linter adds to an Example body do not count against the README snippet.
func withoutBlankLines(s string) string {
	var kept []string

	for _, line := range strings.Split(strings.TrimSpace(s), "\n") {
		if strings.TrimSpace(line) != "" {
			kept = append(kept, line)
		}
	}

	return strings.Join(kept, "\n")
}
