package main

import (
	"context"
	"net/http"
	"net/http/httptest"
	"testing"

	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/trie"
)

func TestStateReads(t *testing.T) {
	addr := common.Address{1}
	r := &reader{accounts: map[common.Address]*types.StateAccount{addr: nil}}
	if v, err := r.Account(addr); err != nil || v != nil {
		t.Fatalf("missing account %v %v", v, err)
	}
	if slot, err := r.Storage(addr, common.Hash{2}); err != nil || slot != (common.Hash{}) {
		t.Fatal("storage for absent account")
	}
	if data, err := r.verify(types.EmptyRootHash, addr[:], nil); err != nil || data != nil {
		t.Fatal("empty proof for empty root")
	}
	if _, err := r.verify(common.Hash{1}, addr[:], nil); err == nil {
		t.Fatal("missing proof accepted")
	}
	if _, err := r.verify(common.Hash{1}, addr[:], []string{"invalid"}); err == nil {
		t.Fatal("malformed proof accepted")
	}
}

func TestReadBudget(t *testing.T) {
	l := &limited{max: 1, count: 1}
	req := httptest.NewRequestWithContext(context.Background(), http.MethodPost, "http://127.0.0.1:0", nil)
	if _, err := l.RoundTrip(req); err == nil || err.Error() != "read budget exhausted" || l.count != 1 {
		t.Fatal("read budget")
	}
}

func TestMissingProofDoesNotUseUnknownState(t *testing.T) {
	r := &reader{accounts: map[common.Address]*types.StateAccount{}}
	if r.supplement(nil, nil, &trie.MissingNodeError{}) == nil {
		t.Fatal("missing account accepted")
	}
}
