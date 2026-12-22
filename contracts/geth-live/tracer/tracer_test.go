package tracer

import (
	"bytes"
	"encoding/json"
	"errors"
	"math/big"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ethereum/go-ethereum/common"
	"github.com/ethereum/go-ethereum/consensus/ethash"
	"github.com/ethereum/go-ethereum/core"
	"github.com/ethereum/go-ethereum/core/rawdb"
	"github.com/ethereum/go-ethereum/core/tracing"
	"github.com/ethereum/go-ethereum/core/types"
	"github.com/ethereum/go-ethereum/core/vm"
	"github.com/ethereum/go-ethereum/core/vm/program"
	"github.com/ethereum/go-ethereum/crypto"
	"github.com/ethereum/go-ethereum/eth/tracers"
	"github.com/ethereum/go-ethereum/params"
)

func liveHooks(t *testing.T, dir string) *tracing.Hooks {
	t.Helper()
	cfg, err := json.Marshal(config{Dir: dir, ChainID: 1})
	if err != nil {
		t.Fatal(err)
	}
	hooks, err := tracers.LiveDirectory.New("dcn", cfg)
	if err != nil {
		t.Fatal(err)
	}
	return hooks
}

func readBlock(t *testing.T, dir string, b *types.Block) block {
	t.Helper()
	path := filepath.Join(dir, b.Hash().Hex()+".json")
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm()&0077 != 0 {
		t.Fatal("spool file is not private")
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	for _, field := range bytes.Split(data, []byte(`"`)) {
		if bytes.HasPrefix(field, []byte("0x")) && !bytes.Equal(field, bytes.ToLower(field)) {
			t.Errorf("non-lowercase hex field %q", field)
		}
	}
	var out block
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&out); err != nil {
		t.Fatal(err)
	}
	if out.Version != 1 || out.ChainID != 1 || out.Height != b.NumberU64() || out.Hash != b.Hash() || out.Parent != b.ParentHash() || out.Transactions == nil {
		t.Fatalf("invalid envelope: %+v", out)
	}
	return out
}

// Run the registered live hooks through Geth's actual in-memory block importer.
// The outer caller catches a reverted subtree and then performs another call.
func TestGethImport(t *testing.T) {
	dir := t.TempDir()
	key, err := crypto.GenerateKey()
	if err != nil {
		t.Fatal(err)
	}
	origin := crypto.PubkeyToAddress(key.PublicKey)
	outer, inner, leaf := common.Address{0xaa}, common.Address{0xbb}, common.Address{0xcc}
	rootCode := program.New().Call(nil, inner, 0, 0, 0, 0, 0).Op(vm.POP).StaticCall(nil, leaf, 0, 0, 0, 0).Op(vm.STOP).Bytes()
	innerCode := program.New().DelegateCall(nil, leaf, 0, 0, 0, 0).Push(0).Push(0).Op(vm.REVERT).Bytes()
	genesis := &core.Genesis{Config: params.TestChainConfig, BaseFee: big.NewInt(params.InitialBaseFee),
		Alloc: types.GenesisAlloc{
			origin: {Balance: big.NewInt(1_000_000_000_000_000_000)},
			outer:  {Balance: new(big.Int), Code: rootCode},
			inner:  {Balance: new(big.Int), Code: innerCode},
			leaf:   {Balance: new(big.Int), Code: []byte{byte(vm.STOP)}},
		}}
	engine := ethash.NewFaker()
	cfg := core.DefaultConfig()
	cfg.VmConfig.Tracer = liveHooks(t, dir)
	db := rawdb.NewMemoryDatabase()
	defer db.Close()
	chain, err := core.NewBlockChain(db, genesis, engine, cfg)
	if err != nil {
		t.Fatal(err)
	}
	defer chain.Stop()
	gen, blocks, receipts := core.GenerateChainWithGenesis(genesis, engine, 2, func(i int, g *core.BlockGen) {
		if i != 0 {
			return
		}
		for _, addr := range []common.Address{outer, inner} {
			tx, err := types.SignTx(types.NewTransaction(g.TxNonce(origin), addr, new(big.Int), 150000, g.BaseFee(), []byte{0xab, 0xcd, 0xef, 0x01, 0x42}), types.LatestSigner(genesis.Config), key)
			if err != nil {
				t.Fatal(err)
			}
			g.AddTx(tx)
		}
	})
	defer gen.Close()
	if n, err := chain.InsertChain(blocks); err != nil {
		t.Fatalf("import at %d: %v", n, err)
	}
	out := readBlock(t, dir, blocks[0])
	if out.Source != live || len(out.Transactions) != 2 {
		t.Fatalf("unexpected block %+v", out)
	}
	for i, tx := range out.Transactions {
		if tx.Index != i || tx.Hash != blocks[0].Transactions()[i].Hash() || tx.GasUsed != receipts[0][i].GasUsed || tx.Success != (i == 0) {
			t.Fatalf("transaction %d: %+v", i, tx)
		}
	}
	c := out.Transactions[0].Calls
	if len(c) != 4 || c[0].From != origin || c[0].To != outer || c[0].Selector == nil || *c[0].Selector != "0xabcdef01" || !c[0].Success || c[0].Reverted {
		t.Fatalf("unexpected root/tree: %+v", c)
	}
	if c[1].Op != "CALL" || c[1].Depth != 1 || c[1].Success || !c[1].Reverted || c[1].Selector != nil || c[2].Op != "DELEGATECALL" || c[2].Depth != 2 || !c[2].Success || !c[2].Reverted || c[2].From != inner || c[2].To != leaf {
		t.Fatalf("invalid inner subtree: %+v", c)
	}
	if c[3].Depth != 1 || c[3].Op != "STATICCALL" || !c[3].Success || c[3].Reverted {
		t.Fatalf("sibling lost after revert: %+v", c[3])
	}
	failed := out.Transactions[1].Calls
	if len(failed) != 2 || failed[0].Success || !failed[0].Reverted || !failed[1].Success || !failed[1].Reverted {
		t.Fatalf("invalid failed root: %+v", failed)
	}
	if got := readBlock(t, dir, blocks[1]); len(got.Transactions) != 0 {
		t.Fatal("empty block acquired calls")
	}
}

func fixture(n int) *types.Block {
	body := types.Body{}
	for i := 0; i < n; i++ {
		body.Transactions = append(body.Transactions, types.NewTx(&types.LegacyTx{Nonce: uint64(i), Data: []byte{0xab, 0xcd, 0xef, 1}}))
	}
	return types.NewBlockWithHeader(&types.Header{Number: big.NewInt(42), ParentHash: common.Hash{0xde}}).WithBody(body)
}

func emitCreation(h *tracing.Hooks, b *types.Block, index int) {
	tx := b.Transactions()[index]
	h.OnTxStart(nil, tx, common.Address{})
	h.OnEnter(0, byte(vm.CREATE), common.Address{}, common.Address{1}, tx.Data(), 0, nil)
	h.OnEnter(1, byte(vm.CREATE2), common.Address{1}, common.Address{2}, tx.Data(), 0, nil)
	h.OnExit(1, nil, 0, nil, false)
	h.OnEnter(1, byte(vm.SELFDESTRUCT), common.Address{1}, common.Address{2}, nil, 0, nil)
	h.OnExit(1, nil, 0, nil, false)
	h.OnExit(0, nil, 0, nil, false)
	h.OnTxEnd(&types.Receipt{TransactionIndex: uint(index), BlockHash: b.Hash(), TxHash: tx.Hash(), Status: 1, GasUsed: 12345}, nil)
}

func TestReplayPrefixAndSystemCalls(t *testing.T) {
	dir := t.TempDir()
	h, status, err := NewReplay(dir, 1)
	if err != nil {
		t.Fatal(err)
	}
	b := fixture(2)
	h.OnBlockStart(tracing.BlockEvent{Block: b})
	for i := 0; i < 2; i++ {
		h.OnEnter(0, byte(vm.CALL), common.Address{}, common.Address{}, nil, 0, nil)
		h.OnExit(0, nil, 0, nil, false)
		if i == 0 {
			emitCreation(h, b, 0)
		}
	}
	h.OnBlockEnd(nil)
	if err := status(); err != nil {
		t.Fatal(err)
	}
	got := readBlock(t, dir, b)
	if got.Source != replay || len(got.Transactions) != 1 || len(got.Transactions[0].Calls) != 3 {
		t.Fatalf("invalid replay: %+v", got)
	}
	for _, c := range got.Transactions[0].Calls {
		if c.Selector != nil {
			t.Fatalf("unexpected selector %+v", c)
		}
	}
}

func TestLiveRefusesPrefixAndWrongChain(t *testing.T) {
	dir := t.TempDir()
	h := liveHooks(t, dir)
	b := fixture(2)
	h.OnBlockchainInit(params.MainnetChainConfig)
	h.OnBlockStart(tracing.BlockEvent{Block: b})
	emitCreation(h, b, 0)
	h.OnBlockEnd(nil)
	h.OnBlockchainInit(&params.ChainConfig{ChainID: big.NewInt(42)})
	h.OnBlockStart(tracing.BlockEvent{Block: b})
	emitCreation(h, b, 0)
	emitCreation(h, b, 1)
	h.OnBlockEnd(nil)
	if names, err := os.ReadDir(dir); err != nil || len(names) != 0 {
		t.Fatalf("invalid spool %v: %v", names, err)
	}
}

func TestErrorsDoNotPublishAndNextBlockRecovers(t *testing.T) {
	b := fixture(2)
	fail := errors.New("invalid execution")
	cases := map[string]func(*tracing.Hooks) error{
		"dropped block":       func(h *tracing.Hooks) error { emitCreation(h, b, 0); return fail },
		"out of order":        func(h *tracing.Hooks) error { emitCreation(h, b, 1); return nil },
		"missing transaction": func(h *tracing.Hooks) error { return nil },
		"unfinished":          func(h *tracing.Hooks) error { h.OnTxStart(nil, b.Transactions()[0], common.Address{}); return nil },
		"invalid depth": func(h *tracing.Hooks) error {
			h.OnTxStart(nil, b.Transactions()[0], common.Address{})
			h.OnEnter(1, byte(vm.CALL), common.Address{}, common.Address{}, nil, 0, nil)
			return nil
		},
		"missing receipt": func(h *tracing.Hooks) error {
			h.OnTxStart(nil, b.Transactions()[0], common.Address{})
			h.OnEnter(0, byte(vm.CREATE), common.Address{}, common.Address{}, nil, 0, nil)
			h.OnExit(0, nil, 0, nil, false)
			h.OnTxEnd(nil, nil)
			return nil
		},
		"tx failure": func(h *tracing.Hooks) error {
			h.OnTxStart(nil, b.Transactions()[0], common.Address{})
			h.OnTxEnd(nil, fail)
			return nil
		},
	}
	for name, run := range cases {
		t.Run(name, func(t *testing.T) {
			dir := t.TempDir()
			h, status, err := NewReplay(dir, 1)
			if err != nil {
				t.Fatal(err)
			}
			h.OnBlockStart(tracing.BlockEvent{Block: b})
			h.OnBlockEnd(run(h))
			if status() == nil {
				t.Fatal("expected error")
			}
			if names, err := os.ReadDir(dir); err != nil || len(names) != 0 {
				t.Fatalf("invalid spool %v: %v", names, err)
			}
			h.OnBlockStart(tracing.BlockEvent{Block: b})
			emitCreation(h, b, 0)
			h.OnBlockEnd(nil)
			if err := status(); err != nil {
				t.Fatalf("next block failed: %v", err)
			}
			readBlock(t, dir, b)
		})
	}
}

func TestConfigAndLimits(t *testing.T) {
	for _, raw := range []string{`{}`, `{"chain_id":1,"dir":"."}`, `{"chain_id":1,"dir":"/","rpc":true}`, `{}{}`} {
		if _, err := newLive(json.RawMessage(raw)); err == nil {
			t.Fatalf("accepted config %s", raw)
		}
	}
	dir := t.TempDir()
	r, err := newRecorder(config{Dir: dir, ChainID: 1}, replay)
	if err != nil {
		t.Fatal(err)
	}
	b := fixture(1)
	r.startBlock(tracing.BlockEvent{Block: b})
	r.startTx(nil, b.Transactions()[0], common.Address{})
	r.frames = maxBlockBytes / 160
	r.enter(0, byte(vm.CREATE), common.Address{}, common.Address{}, nil, 0, nil)
	r.endBlock(nil)
	if r.err == nil || !strings.Contains(r.err.Error(), "budget") {
		t.Fatalf("frame limit not enforced: %v", r.err)
	}
	// The exact JSON limit is tighter than the early memory guard.
	oversized := &block{Transactions: []transaction{{Calls: make([]call, maxBlockBytes/160)}}}
	if err := publish(dir, oversized); err == nil || !strings.Contains(err.Error(), "size") {
		t.Fatalf("JSON size limit not enforced: %v", err)
	}
	if names, err := os.ReadDir(dir); err != nil || len(names) != 0 {
		t.Fatalf("unexpected spool %v: %v", names, err)
	}
}
