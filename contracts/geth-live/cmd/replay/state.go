// The replay utility is read-only. It resolves state at the parent of the
// selected block and checks proofs against that header before exposing data.
package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"math/big"
	"sync"

	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/common/hexutil"
	"github.com/ethereum/go-ethereum/core/stateless"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/crypto"
	"github.com/ethereum/go-ethereum/ethclient"
	"github.com/ethereum/go-ethereum/ethclient/gethclient"
	"github.com/ethereum/go-ethereum/ethdb/memorydb"
	"github.com/ethereum/go-ethereum/rlp"
	"github.com/ethereum/go-ethereum/trie"
)

type reader struct {
	sync.Mutex
	witness  *stateless.Witness
	ctx      context.Context
	eth      *ethclient.Client
	proofs   *gethclient.Client
	parent   *types.Header
	accounts map[common.Address]*types.StateAccount
	codes    map[common.Hash][]byte
	slots    map[[52]byte]common.Hash
	err      error
}

func (r *reader) Error() error { r.Lock(); defer r.Unlock(); return r.err }
func (r *reader) verify(root common.Hash, key []byte, nodes []string) ([]byte, error) {
	if root == types.EmptyRootHash && len(nodes) == 0 {
		return nil, nil
	}
	db := memorydb.New()
	for _, s := range nodes {
		v, err := hexutil.Decode(s)
		if err != nil {
			return nil, err
		}
		if r.witness != nil {
			r.witness.State[string(v)] = struct{}{}
		}
		if err = db.Put(crypto.Keccak256(v), v); err != nil {
			return nil, err
		}
	}
	return trie.VerifyProof(root, crypto.Keccak256(key), db)
}
func (r *reader) account(a common.Address) (*types.StateAccount, error) {
	if r.err != nil {
		return nil, r.err
	}
	if v, ok := r.accounts[a]; ok {
		if v == nil {
			return nil, nil
		}
		return v.Copy(), nil
	}
	p, err := r.proofs.GetProof(r.ctx, a, nil, r.parent.Number)
	if err != nil {
		return nil, fmt.Errorf("read account %s: %w", a, err)
	}
	raw, err := r.verify(r.parent.Root, a[:], p.AccountProof)
	if err != nil {
		return nil, fmt.Errorf("account proof: %w", err)
	}
	if raw == nil {
		r.accounts[a] = nil
		return nil, nil
	}
	var acct types.StateAccount
	if err = rlp.DecodeBytes(raw, &acct); err != nil {
		return nil, err
	}
	r.accounts[a] = &acct
	return acct.Copy(), nil
}
func (r *reader) Account(a common.Address) (*types.StateAccount, error) {
	r.Lock()
	defer r.Unlock()
	v, err := r.account(a)
	if err != nil {
		r.err = err
	}
	return v, err
}
func (r *reader) Storage(a common.Address, k common.Hash) (common.Hash, error) {
	r.Lock()
	defer r.Unlock()
	v, err := r.storage(a, k)
	if err != nil {
		r.err = err
	}
	return v, err
}
func (r *reader) storage(a common.Address, k common.Hash) (common.Hash, error) {
	var zero common.Hash
	id := [52]byte{}
	copy(id[:20], a[:])
	copy(id[20:], k[:])
	if v, ok := r.slots[id]; ok {
		return v, nil
	}
	acct, err := r.account(a)
	if err != nil || acct == nil || acct.Root == types.EmptyRootHash {
		return zero, err
	}
	p, err := r.proofs.GetProof(r.ctx, a, []string{k.Hex()}, r.parent.Number)
	if err != nil {
		return zero, fmt.Errorf("read storage %s: %w", a, err)
	}
	if len(p.StorageProof) != 1 {
		return zero, errors.New("missing slot proof")
	}
	raw, err := r.verify(acct.Root, k[:], p.StorageProof[0].Proof)
	if err != nil {
		return zero, fmt.Errorf("storage proof: %w", err)
	}
	if raw != nil {
		var v big.Int
		if err = rlp.DecodeBytes(raw, &v); err != nil {
			return zero, err
		}
		if v.BitLen() > 256 {
			return zero, errors.New("invalid storage value")
		}
		zero = common.BigToHash(&v)
	}
	r.slots[id] = zero
	return zero, nil
}
func (r *reader) Code(a common.Address, h common.Hash) []byte {
	r.Lock()
	defer r.Unlock()
	if r.err != nil || h == types.EmptyCodeHash {
		return nil
	}
	if v, ok := r.codes[h]; ok {
		return bytes.Clone(v)
	}
	v, err := r.eth.CodeAt(r.ctx, a, r.parent.Number)
	if err != nil {
		r.err = err
		return nil
	}
	if crypto.Keccak256Hash(v) != h {
		r.err = errors.New("code hash mismatch")
		return nil
	}
	if r.witness != nil {
		r.witness.AddCode(v)
	}
	r.codes[h] = v
	return bytes.Clone(v)
}
func (r *reader) CodeSize(a common.Address, h common.Hash) int { return len(r.Code(a, h)) }
func (r *reader) Has(a common.Address, h common.Hash) bool     { return len(r.Code(a, h)) > 0 }
