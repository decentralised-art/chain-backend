package main

import (
	"bytes"
	"errors"
	"fmt"
	"slices"

	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/core/state"
	"github.com/ethereum/go-ethereum/core/stateless"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/crypto"
	"github.com/ethereum/go-ethereum/rlp"
	"github.com/ethereum/go-ethereum/trie"
	"github.com/ethereum/go-ethereum/triedb"
)

// Deleting a slot can collapse a branch. Its sibling need not be visited by
// any VM read, so it may be absent from all the parent proofs. Load the
// post-state exclusion proofs and put the cleared slots back in a scratch
// Geth trie. Only the exact node requested by the parent trie can be used.
// ProcessBlock always starts again at the original parent state root.
func (r *reader) supplement(head *types.Header, st *state.StateDB, missing *trie.MissingNodeError) error {
	var addr common.Address
	found := false
	for a := range r.accounts {
		if crypto.Keccak256Hash(a[:]) == missing.Owner {
			addr = a
			found = true
			break
		}
	}
	if !found {
		return errors.New("no storage account for missing node")
	}
	var keys []common.Hash
	for id, v := range r.slots {
		if bytes.Equal(id[:20], addr[:]) && v != (common.Hash{}) {
			key := common.BytesToHash(id[20:])
			if st.GetState(addr, key) == (common.Hash{}) {
				keys = append(keys, key)
			}
		}
	}
	if err := st.Error(); err != nil {
		return err
	}
	if len(keys) == 0 {
		return errors.New("no cleared storage slots")
	}
	slices.SortFunc(keys, func(a, b common.Hash) int { return bytes.Compare(a[:], b[:]) })
	post := &reader{ctx: r.ctx, eth: r.eth, proofs: r.proofs, parent: head, accounts: make(map[common.Address]*types.StateAccount), slots: make(map[[52]byte]common.Hash), witness: &stateless.Witness{State: make(map[string]struct{})}}
	acct, err := post.Account(addr)
	if err != nil {
		return err
	}
	if acct == nil {
		return errors.New("missing post-state account")
	}
	for _, key := range keys {
		val, err := post.Storage(addr, key)
		if err != nil {
			return err
		}
		if val != (common.Hash{}) {
			return errors.New("storage deletion disagrees with post-state")
		}
	}
	db := post.witness.MakeHashDB()
	defer db.Close()
	td := triedb.NewDatabase(db, triedb.HashDefaults)
	defer td.Close()
	tree, err := trie.New(trie.TrieID(acct.Root), td)
	if err != nil {
		return err
	}
	for _, key := range keys {
		old, err := r.Storage(addr, key)
		if err != nil {
			return err
		}
		data, err := rlp.EncodeToBytes(common.TrimLeftZeroes(old[:]))
		if err != nil {
			return err
		}
		if err = tree.Update(crypto.Keccak256(key[:]), data); err != nil {
			return err
		}
	}
	_, nodes := tree.Commit(false)
	if nodes != nil {
		for _, node := range nodes.Nodes {
			if len(node.Blob) > 0 && crypto.Keccak256Hash(node.Blob) == missing.NodeHash {
				r.witness.State[string(node.Blob)] = struct{}{}
				return nil
			}
		}
	}
	return fmt.Errorf("incomplete post-state proof for %d cleared slots", len(keys))
}
