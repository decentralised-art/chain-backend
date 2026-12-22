// Package tracer records transaction call trees for DCN during Geth block import.
// The callbacks deliberately avoid RPC, account reads and per-opcode inspection.
package tracer

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"os"
	"path/filepath"

	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/common/hexutil"
	"github.com/ethereum/go-ethereum/core/tracing"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/core/vm"
	"github.com/ethereum/go-ethereum/eth/tracers"
	"github.com/ethereum/go-ethereum/log"
	"github.com/ethereum/go-ethereum/params"
)

const (
	maxBlockBytes = 2 << 20
	maxDepth      = 1025 // Includes a call rejected for exceeding the EVM depth limit.
	live          = "geth_live"
	replay        = "geth_replay"
)

func init() {
	tracers.LiveDirectory.Register("dcn", newLive)
}

type config struct {
	Dir     string `json:"dir"`
	ChainID uint64 `json:"chain_id"`
}

type block struct {
	Version      int           `json:"version"`
	ChainID      uint64        `json:"chain_id"`
	Height       uint64        `json:"height"`
	Hash         common.Hash   `json:"hash"`
	Parent       common.Hash   `json:"parent"`
	Source       string        `json:"source"`
	Transactions []transaction `json:"transactions"`
}

type transaction struct {
	Index   int         `json:"tx_index"`
	Hash    common.Hash `json:"tx_hash"`
	GasUsed uint64      `json:"gas_used"`
	Success bool        `json:"success"`
	Calls   []call      `json:"calls"`
}

type call struct {
	Depth    int            `json:"depth"`
	Op       string         `json:"op"`
	From     common.Address `json:"from"`
	To       common.Address `json:"to"`
	Selector *string        `json:"selector"`
	Success  bool           `json:"success"`
	Reverted bool           `json:"reverted"`
	parent   int
}

// Geth dispatches these hooks sequentially within a single block importer.
type recorder struct {
	config
	source    string
	chainOK   bool
	canonical *types.Block
	out       *block
	tx        *transaction
	stack     []int
	frames    int
	err       error
}

func newLive(raw json.RawMessage) (*tracing.Hooks, error) {
	var cfg config
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&cfg); err != nil {
		return nil, fmt.Errorf("dcn tracer config: %w", err)
	}
	if dec.Decode(new(any)) != io.EOF {
		return nil, errors.New("dcn tracer expects one config object")
	}
	r, err := newRecorder(cfg, live)
	if err != nil {
		return nil, err
	}
	return r.hooks(), nil
}

// NewReplay applies the same hooks to a local block replay. Unlike live import,
// replay may end at a transaction boundary before the last transaction.
// Check the returned error accessor immediately after each OnBlockEnd.
func NewReplay(dir string, chainID uint64) (*tracing.Hooks, func() error, error) {
	r, err := newRecorder(config{Dir: dir, ChainID: chainID}, replay)
	if err != nil {
		return nil, nil, err
	}
	return r.hooks(), func() error { return r.err }, nil
}

func newRecorder(cfg config, source string) (*recorder, error) {
	if cfg.ChainID == 0 || !filepath.IsAbs(cfg.Dir) {
		return nil, errors.New("dcn tracer requires a positive chain_id and absolute dir")
	}
	if err := os.MkdirAll(cfg.Dir, 0700); err != nil {
		return nil, err
	}
	info, err := os.Lstat(cfg.Dir)
	if err != nil {
		return nil, err
	}
	if !info.IsDir() || info.Mode().Perm()&0022 != 0 {
		return nil, errors.New("dcn spool must be a directory without group or public write access")
	}
	return &recorder{config: cfg, source: source, chainOK: source == replay}, nil
}

func (r *recorder) hooks() *tracing.Hooks {
	return &tracing.Hooks{
		OnBlockchainInit: func(c *params.ChainConfig) {
			r.chainOK = c != nil && c.ChainID != nil && c.ChainID.IsUint64() && c.ChainID.Uint64() == r.ChainID
			if !r.chainOK {
				log.Error("DCN tracer chain ID mismatch", "expected", r.ChainID)
			}
		},
		OnBlockStart: r.startBlock, OnBlockEnd: r.endBlock,
		OnTxStart: r.startTx, OnTxEnd: r.endTx,
		OnEnter: r.enter, OnExit: r.exit,
	}
}

func (r *recorder) startBlock(ev tracing.BlockEvent) {
	r.err = nil
	r.canonical, r.out, r.tx = nil, nil, nil
	r.frames, r.stack = 0, r.stack[:0]
	if !r.chainOK || ev.Block == nil {
		r.err = errors.New("uninitialized block or wrong chain ID")
		return
	}
	b := ev.Block
	r.canonical = b
	r.out = &block{Version: 1, ChainID: r.ChainID, Height: b.NumberU64(), Hash: b.Hash(), Parent: b.ParentHash(), Source: r.source, Transactions: []transaction{}}
}

func (r *recorder) startTx(_ *tracing.VMContext, tx *types.Transaction, _ common.Address) {
	if r.err != nil || r.out == nil {
		return
	}
	i := len(r.out.Transactions)
	if r.tx != nil || tx == nil || i >= len(r.canonical.Transactions()) || tx.Hash() != r.canonical.Transactions()[i].Hash() {
		r.err = fmt.Errorf("unexpected transaction at index %d", i)
		return
	}
	r.tx = &transaction{Index: i, Hash: tx.Hash()}
}

func (r *recorder) enter(depth int, typ byte, from, to common.Address, input []byte, _ uint64, _ *big.Int) {
	// Protocol system calls outside a transaction have no transaction hash.
	if r.err != nil || r.tx == nil {
		return
	}
	if depth != len(r.stack) || depth > maxDepth || (depth == 0 && len(r.tx.Calls) != 0) {
		r.err = fmt.Errorf("invalid call depth %d in transaction %d", depth, r.tx.Index)
		return
	}
	// The smallest wire frame exceeds 160 bytes. Bound temporary storage even
	// when a block contains many repeated inexpensive calls.
	if r.frames >= maxBlockBytes/160 {
		r.err = errors.New("block exceeds DCN call budget")
		return
	}
	op := vm.OpCode(typ)
	c := call{Depth: depth, Op: op.String(), From: from, To: to, parent: -1}
	if depth > 0 {
		c.parent = r.stack[depth-1]
	} else if op != vm.CALL && op != vm.CREATE {
		r.err = errors.New("invalid root opcode")
		return
	}
	switch op {
	case vm.CALL, vm.CALLCODE, vm.STATICCALL, vm.DELEGATECALL:
		if len(input) >= 4 {
			s := hexutil.Encode(input[:4])
			c.Selector = &s
		}
	case vm.CREATE, vm.CREATE2, vm.SELFDESTRUCT:
	default:
		r.err = fmt.Errorf("unsupported frame opcode %d", typ)
		return
	}
	r.stack = append(r.stack, len(r.tx.Calls))
	r.tx.Calls = append(r.tx.Calls, c)
	r.frames++
}

func (r *recorder) exit(depth int, _ []byte, _ uint64, err error, reverted bool) {
	if r.err != nil || r.tx == nil {
		return
	}
	if depth < 0 || depth != len(r.stack)-1 {
		r.err = fmt.Errorf("unmatched frame exit at depth %d", depth)
		return
	}
	c := &r.tx.Calls[r.stack[depth]]
	c.Success = err == nil
	c.Reverted = reverted
	r.stack = r.stack[:depth]
}

func (r *recorder) endTx(receipt *types.Receipt, err error) {
	if r.err != nil || r.out == nil {
		return
	}
	if err != nil {
		r.err = fmt.Errorf("transaction processing: %w", err)
		return
	}
	tx := r.tx
	if tx == nil || len(tx.Calls) == 0 || len(r.stack) != 0 {
		r.err = errors.New("missing or incomplete call tree")
		return
	}
	if receipt == nil || receipt.TxHash != tx.Hash || receipt.TransactionIndex != uint(tx.Index) || receipt.BlockHash != r.out.Hash || receipt.Status > 1 {
		r.err = fmt.Errorf("receipt mismatch at transaction %d", tx.Index)
		return
	}
	tx.GasUsed = receipt.GasUsed
	tx.Success = receipt.Status == types.ReceiptStatusSuccessful
	if tx.Calls[0].Success != tx.Success || tx.Calls[0].Reverted == tx.Success {
		r.err = fmt.Errorf("root outcome mismatch at transaction %d", tx.Index)
		return
	}
	// A successful child can lose its effects when a parent reverts. Preorder
	// guarantees the parent's final effective flag is available in one pass.
	for i := 1; i < len(tx.Calls); i++ {
		f := &tx.Calls[i]
		f.Reverted = f.Reverted || tx.Calls[f.parent].Reverted
	}
	r.out.Transactions = append(r.out.Transactions, *tx)
	r.tx = nil
}

func (r *recorder) endBlock(err error) {
	defer func() { r.out, r.tx, r.canonical = nil, nil, nil }()
	if err != nil {
		r.err = fmt.Errorf("block processing: %w", err)
	}
	if r.err == nil {
		switch {
		case r.out == nil || r.tx != nil:
			r.err = errors.New("missing block start or unfinished transaction")
		case len(r.out.Transactions) != len(r.canonical.Transactions()) && (r.source == live || len(r.out.Transactions) == 0):
			r.err = errors.New("incomplete DCN block")
		default:
			r.err = publish(r.Dir, r.out)
		}
	}
	if r.err != nil {
		log.Error("DCN trace not published", "err", r.err, "dir", r.Dir, "block", r.canonicalHash())
	}
}

func (r *recorder) canonicalHash() common.Hash {
	if r.canonical == nil {
		return common.Hash{}
	}
	return r.canonical.Hash()
}

// Publish only a complete file. A shipper must check canonicality separately
// because Geth may subsequently reorganize this height.
func publish(dir string, b *block) error {
	data, err := json.Marshal(b)
	if err != nil {
		return err
	}
	if len(data) > maxBlockBytes {
		return fmt.Errorf("DCN block size %d exceeds %d bytes", len(data), maxBlockBytes)
	}
	f, err := os.CreateTemp(dir, ".dcn-*")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	if _, err = f.Write(data); err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	return os.Rename(f.Name(), filepath.Join(dir, b.Hash.Hex()+".json"))
}
