// A full-block cross-check feeds the authenticated read set to the ordinary
// Geth execution and validation path. It runs offline with an ephemeral DB.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"

	"github.com/ethereum/go-ethereum/consensus/beacon"
	"github.com/ethereum/go-ethereum/consensus/ethash"
	"github.com/ethereum/go-ethereum/core"
	"github.com/ethereum/go-ethereum/core/rawdb"
	"github.com/ethereum/go-ethereum/core/stateless"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/eth/tracers"
)

func checkBlock(ctx context.Context, b *types.Block, w *stateless.Witness, expectedDir string) error {
	dir, err := os.MkdirTemp("", "dcn-block-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)
	cfg := core.DefaultConfig()
	cfg.StateScheme = rawdb.HashScheme
	cfg.SnapshotLimit = 0
	cfg.NoPrefetch = true
	cfg.TxLookupLimit = -1
	conf, err := json.Marshal(map[string]any{"dir": dir, "chain_id": 1})
	if err != nil {
		return err
	}
	cfg.VmConfig.Tracer, err = tracers.LiveDirectory.New("dcn", conf)
	if err != nil {
		return err
	}
	db := w.MakeHashDB()
	defer db.Close()
	chain, err := core.NewBlockChain(db, core.DefaultGenesisBlock(), beacon.New(ethash.NewFaker()), cfg)
	if err != nil {
		return err
	}
	defer chain.Stop()
	if _, err = chain.ProcessBlock(ctx, w.Root(), b, core.ExecuteConfig{EnableTracer: true}); err != nil {
		return fmt.Errorf("Geth ProcessBlock: %w", err)
	}
	name := b.Hash().Hex() + ".json"
	live, err := os.ReadFile(filepath.Join(dir, name))
	if err != nil {
		return err
	}
	replay, err := os.ReadFile(filepath.Join(expectedDir, name))
	if err != nil {
		return err
	}
	if !bytes.Contains(live, []byte(`"source":"geth_live"`)) || !bytes.Equal(bytes.Replace(live, []byte(`"source":"geth_live"`), []byte(`"source":"geth_replay"`), 1), replay) {
		return errors.New("ProcessBlock tracer differs from local replay")
	}
	return nil
}
