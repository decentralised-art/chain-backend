// Replay a contiguous prefix, or all transactions, of a post-Merge mainnet
// block. The test utility never signs, broadcasts, or submits RPC writes.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"math/big"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"dcn.local/geth-live/tracer"
	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/consensus"
	"github.com/ethereum/go-ethereum/core"
	"github.com/ethereum/go-ethereum/core/state"
	"github.com/ethereum/go-ethereum/core/stateless"
	"github.com/ethereum/go-ethereum/core/tracing"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/core/vm"
	"github.com/ethereum/go-ethereum/ethclient"
	"github.com/ethereum/go-ethereum/ethclient/gethclient"
	"github.com/ethereum/go-ethereum/params"
	"github.com/ethereum/go-ethereum/rpc"
	"github.com/ethereum/go-ethereum/trie"
)

type headers struct {
	ctx       context.Context
	eth       *ethclient.Client
	parent    *types.Header
	ancestors []*types.Header
	err       error
}

func (h *headers) Config() *params.ChainConfig  { return params.MainnetChainConfig }
func (h *headers) CurrentHeader() *types.Header { return h.parent }
func (h *headers) Engine() consensus.Engine     { return nil } // explicit block author below
func (h *headers) GetHeader(hash common.Hash, n uint64) *types.Header {
	b := h.GetHeaderByNumber(n)
	if b == nil || b.Hash() != hash {
		h.err = fmt.Errorf("noncanonical ancestor %d", n)
		return nil
	}
	if b != h.parent {
		h.ancestors = append(h.ancestors, b)
	}
	return b
}
func (h *headers) GetHeaderByNumber(n uint64) *types.Header {
	if h.err != nil {
		return nil
	}
	if n == h.parent.Number.Uint64() {
		return h.parent
	}
	b, err := h.eth.HeaderByNumber(h.ctx, new(big.Int).SetUint64(n))
	if err != nil {
		h.err = err
	}
	return b
}
func (h *headers) GetHeaderByHash(hash common.Hash) *types.Header {
	if h.err != nil {
		return nil
	}
	b, err := h.eth.HeaderByHash(h.ctx, hash)
	if err != nil {
		h.err = err
	}
	return b
}

type limited struct {
	count, max int
	next       time.Time
	delay      time.Duration
}

func (l *limited) RoundTrip(req *http.Request) (*http.Response, error) {
	if l.count >= l.max {
		return nil, errors.New("read budget exhausted")
	}
	if wait := time.Until(l.next); wait > 0 {
		select {
		case <-req.Context().Done():
			return nil, req.Context().Err()
		case <-time.After(wait):
		}
	}
	l.next = time.Now().Add(l.delay)
	l.count++
	return http.DefaultTransport.RoundTrip(req)
}

func run() error {
	receiptURL := flag.String("receipt-rpc", "", "optional independent RPC for eth_getBlockReceipts")
	url := flag.String("rpc", "", "public read-only Ethereum JSON-RPC endpoint (HTTP or HTTPS)")
	height := flag.Uint64("height", 0, "post-Merge Ethereum block number")
	prefix := flag.Int("prefix", 0, "number of initial transactions, 0 processes all")
	out := flag.String("out", "", "private spool directory")
	budget := flag.Int("max-reads", 512, "upper bound on RPC calls")
	delay := flag.Duration("interval", 225*time.Millisecond, "minimum time between RPC reads")
	validate := flag.Bool("validate-block", false, "cross-check all transactions, receipts and final state with Geth ProcessBlock (requires complete proof paths)")
	flag.Parse()
	if *height < 15537394 || *url == "" || *out == "" || *prefix < 0 || *delay < 0 || *budget < 1 {
		return errors.New("invalid parameters")
	}
	dir, err := filepath.Abs(*out)
	if err != nil {
		return err
	}
	hooks, check, err := tracer.NewReplay(dir, 1)
	if err != nil {
		return err
	}
	// Keep the candidate out of the shipper's inbox until validation succeeds.
	candidate := dir
	if *validate {
		candidate, err = os.MkdirTemp(dir, ".validate-*")
		if err != nil {
			return err
		}
		defer os.RemoveAll(candidate)
		hooks, check, err = tracer.NewReplay(candidate, 1)
		if err != nil {
			return err
		}
	}
	t0 := time.Now()
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Minute)
	defer cancel()
	transport := &limited{max: *budget, delay: *delay}
	client := &http.Client{Timeout: 20 * time.Second, Transport: transport, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	cl, err := rpc.DialHTTPWithClient(*url, client)
	if err != nil {
		return err
	}
	defer cl.Close()
	eth := ethclient.NewClient(cl)
	id, err := eth.ChainID(ctx)
	if err != nil {
		return err
	}
	if id.Cmp(big.NewInt(1)) != 0 {
		return errors.New("expected mainnet")
	}
	num := new(big.Int).SetUint64(*height)
	b, err := eth.BlockByNumber(ctx, num)
	if err != nil {
		return err
	}
	parent, err := eth.HeaderByNumber(ctx, new(big.Int).SetUint64(*height-1))
	if err != nil {
		return err
	}
	if b.NumberU64() != *height || b.ParentHash() != parent.Hash() || parent.Number.Uint64() != *height-1 {
		return errors.New("parent mismatch")
	}
	txs := b.Transactions()
	if types.DeriveSha(txs, trie.NewStackTrie(nil)) != b.TxHash() {
		return errors.New("transactions root mismatch")
	}
	receiptSource := eth
	if *receiptURL != "" {
		other, e := rpc.DialHTTPWithClient(*receiptURL, client)
		if e != nil {
			return e
		}
		defer other.Close()
		receiptSource = ethclient.NewClient(other)
	}
	receipts, err := receiptSource.BlockReceipts(ctx, rpc.BlockNumberOrHashWithNumber(rpc.BlockNumber(*height)))
	if err != nil {
		return err
	}
	if len(receipts) != len(txs) || types.DeriveSha(types.Receipts(receipts), trie.NewStackTrie(nil)) != b.ReceiptHash() {
		return errors.New("receipts root mismatch")
	}
	limit := *prefix
	if limit == 0 {
		limit = len(txs)
	}
	if *validate && limit != len(txs) {
		return errors.New("validation requires a complete block")
	}
	if limit > len(txs) {
		return errors.New("prefix exceeds block length")
	}
	r := &reader{ctx: ctx, eth: eth, proofs: gethclient.New(cl), parent: parent, accounts: make(map[common.Address]*types.StateAccount), codes: make(map[common.Hash][]byte), slots: make(map[[52]byte]common.Hash)}
	if *validate {
		r.witness = &stateless.Witness{Headers: []*types.Header{parent}, Codes: make(map[string]struct{}), State: make(map[string]struct{})}
	}
	st, err := state.NewWithReader(parent.Root, state.NewDatabaseForTesting(), r)
	if err != nil {
		return err
	}
	head := b.Header()
	chain := &headers{ctx: ctx, eth: eth, parent: parent}
	bc := core.NewEVMBlockContext(head, chain, &head.Coinbase)
	evm := vm.NewEVM(bc, state.NewHookedState(st, hooks), chain.Config(), vm.Config{Tracer: hooks, DisableParallelExecution: true})
	defer evm.Release()
	hooks.OnBlockStart(tracing.BlockEvent{Block: b})
	core.PreExecution(ctx, b.BeaconRoot(), parent, chain.Config(), evm, b.Number(), b.Time())
	if err = r.Error(); err != nil {
		return err
	}
	gas := core.NewGasPool(b.GasLimit())
	var consumed uint64
	var logs []*types.Log
	for i, tx := range txs[:limit] {
		st.SetTxContext(tx.Hash(), i, uint32(i+1))
		got, _, applyErr := core.ApplyTransaction(ctx, evm, gas, st, head, tx)
		if err = r.Error(); err != nil {
			return fmt.Errorf("tx %d RPC read %d: %w", i, transport.count, err)
		}
		if chain.err != nil {
			return chain.err
		}
		if err = st.Error(); err != nil {
			return err
		}
		if applyErr != nil {
			return fmt.Errorf("tx %d: %w", i, applyErr)
		}
		want := receipts[i]
		data, e1 := got.MarshalBinary()
		ref, e2 := want.MarshalBinary()
		if e1 != nil || e2 != nil || !bytes.Equal(data, ref) || got.TxHash != want.TxHash || want.BlockHash != b.Hash() || int(want.TransactionIndex) != i || got.GasUsed != want.GasUsed {
			return fmt.Errorf("receipt mismatch at %d", i)
		}
		if *validate {
			logs = append(logs, got.Logs...)
		}
		consumed += got.GasUsed
		fmt.Fprintf(os.Stderr, "tx %d/%d gas %d logs %d reads %d\n", i+1, limit, got.GasUsed, len(got.Logs), transport.count)
	}
	if *validate {
		if _, _, err = core.PostExecution(ctx, chain.Config(), b.Number(), b.Time(), logs, b.Withdrawals(), evm, uint32(limit+1)); err != nil {
			return err
		}
		if err = r.Error(); err != nil {
			return err
		}
		if err = st.Error(); err != nil {
			return err
		}
		if chain.err != nil {
			return chain.err
		}
		r.witness.Headers = append(r.witness.Headers, chain.ancestors...)
	}
	again, err := eth.HeaderByNumber(ctx, num)
	if err != nil {
		return err
	}
	if again.Hash() != b.Hash() {
		return errors.New("block changed during replay")
	}
	hooks.OnBlockEnd(nil)
	if err = check(); err != nil {
		return err
	}
	supplements := 0
	if *validate {
		for {
			err = checkBlock(ctx, b, r.witness, candidate)
			if err == nil {
				break
			}
			var missing *trie.MissingNodeError
			if supplements >= 8 || !errors.As(err, &missing) {
				return err
			}
			if extraErr := r.supplement(head, st, missing); extraErr != nil {
				return fmt.Errorf("%w (extra proof: %v)", err, extraErr)
			}
			supplements++
		}

		if supplements != 0 {
			confirmed, e := eth.HeaderByNumber(ctx, num)
			if e != nil {
				return e
			}
			if confirmed.Hash() != b.Hash() {
				return errors.New("block changed during validation")
			}
		}
		name := b.Hash().Hex() + ".json"
		if err = os.Rename(filepath.Join(candidate, name), filepath.Join(dir, name)); err != nil {
			return err
		}
	}
	stats := map[string]any{
		"height": *height, "hash": b.Hash(), "parent": parent.Hash(), "transactions": len(txs),
		"receipt_matches": limit, "gas_used": consumed, "parent_state_root": parent.Root,
		"accounts": len(r.accounts), "storage_slots": len(r.slots), "contracts": len(r.codes),
		"reads": transport.count, "seconds": time.Since(t0).Seconds(),
	}
	if *validate {
		stats["process_block_match"] = true
		stats["supplemental_nodes"] = supplements
		stats["state_root"] = b.Root()
		stats["witness_nodes"] = len(r.witness.State)
	}
	return json.NewEncoder(os.Stdout).Encode(stats)
}
func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
