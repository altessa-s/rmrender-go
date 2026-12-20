// Copyright 2026 ALTESSA SOLUTIONS INC.
// Use of this source code is governed by an MIT-style license that can be
// found in the LICENSE file.

package rmrender

import (
	"context"
	"errors"
	"testing"
)

// TestCancelFlagAllocationFailure pins that watchFlag fails with ErrOutOfMemory when the
// cancellation flag cannot be allocated.
func TestCancelFlagAllocationFailure(t *testing.T) {
	stop, err := watchFlag(context.Background(), nil)
	if stop != nil {
		stop()
	}

	if !errors.Is(err, ErrOutOfMemory) {
		t.Fatalf("missing cancellation flag: got %v, want ErrOutOfMemory", err)
	}
}
