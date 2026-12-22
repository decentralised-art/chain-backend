import { FunctionFragment } from 'ethers';
import { check, integer, problem } from './input.mjs';
import { assertProfile } from './history-tracing.mjs';

const registered = new WeakSet();

// Delegate ABI spelling (including tuple arrays) to the same parser as calls.
// Bind both filters to one candidate fragment, never to separate overloads.
function signature(value) {
  check(
    typeof value === 'string' &&
      value.length <= 512 &&
      /^[a-zA-Z_$][a-zA-Z_0-9$]*\([a-zA-Z_0-9(),\[\]]*\)$/.test(value),
    'Invalid function signature'
  );
  try {
    if (FunctionFragment.from(value).format('sighash') === value) return value;
  } catch {
    /* Reject noncanonical or malformed types. */
  }
  throw problem(400, 'invalid_request', 'Expected a canonical ABI signature');
}

function methodFilter(db, method, types) {
  let name = null,
    inputs = null;
  if (method !== undefined) {
    check(typeof method === 'string' && method.length <= 512, 'Invalid q_method');
    if (/^[a-zA-Z_$][a-zA-Z_0-9$]*$/.test(method)) name = method;
    else {
      const canonical = signature(method);
      name = canonical.slice(0, canonical.indexOf('('));
      inputs = canonical.slice(name.length + 1, -1);
    }
  }
  if (types !== undefined) {
    check(typeof types === 'string' && types.length <= 509, 'Invalid q_abi');
    signature('f(' + types + ')');
    check(inputs === null || inputs === types, 'q_method and q_abi refer to different signatures');
    inputs = types;
  }
  if (!registered.has(db)) {
    db.function('evm_input_types', { deterministic: true, directOnly: true }, (raw) => {
      try {
        const canonical = FunctionFragment.from(JSON.parse(raw)).format('sighash');
        return canonical.slice(canonical.indexOf('(') + 1, -1);
      } catch {
        return null;
      }
    });
    registered.add(db);
  }
  return { name, inputs };
}

export async function searchCatalogue(svc, query, history, withAnchor = false) {
  const validated = async (page) => {
    const anchor = await svc.assertCatalogue();
    return withAnchor ? { ...page, catalogue_anchor: anchor } : page;
  };
  const { q = '', limit = 25, offset = 0, q_method, q_abi, q_status, q_used } = query;
  check(typeof q === 'string' && q.length <= 128, 'Invalid q');
  integer(limit, 'limit', 1, 100);
  integer(offset, 'offset');
  check([undefined, 'compiled', 'declared'].includes(q_status), 'Invalid q_status');
  check([undefined, true, false, 'true', 'false'].includes(q_used), 'Invalid q_used');
  if ([q_method, q_abi, q_status, q_used].every((x) => x === undefined))
    return validated(svc.list({ q, limit, offset }));

  const { db, chainId } = svc;
  const args = [chainId, q, q];
  let where = ` FROM evm_contracts c WHERE c.chain_id=?
    AND (instr(lower(c.name),lower(?)) OR instr(c.address,lower(?)))`;
  if (q_method !== undefined || q_abi !== undefined) {
    const { name, inputs } = methodFilter(db, q_method, q_abi);
    where += ` AND EXISTS(SELECT 1 FROM json_each(c.abi) f
      WHERE json_extract(f.value,'$.type')='function'
      AND (? IS NULL OR json_extract(f.value,'$.name')=?)
      AND (? IS NULL OR evm_input_types(f.value)=?))`;
    args.push(name, name, inputs, inputs);
  }
  if (q_status !== undefined) {
    // Compilation provenance describes the submitted artifact, not proof of
    // equivalence between a deployed proxy and the declared ABI.
    where += ` AND EXISTS(SELECT 1 FROM evm_provenance p WHERE p.tx_hash=c.tx_hash
      AND coalesce(json_extract(p.detail,'$.artifact_status'),json_extract(p.detail,'$.abi_status'))=?)`;
    args.push(q_status);
  }
  if (q_used !== undefined) {
    assertProfile(svc);
    if (!history || history.chain !== chainId) throw problem(409, 'incomplete_range', 'No execution index');
    const status = await history.status();
    if (
      !status.complete ||
      status.stale ||
      status.tip !== status.indexed_through ||
      db.prepare('SELECT revision FROM evm_history_progress WHERE chain_id=?').get(chainId)?.revision !==
        status.revision
    )
      throw problem(409, 'incomplete_range', 'Usage search requires a complete current execution index');
    // Count successful incoming invocations in the configured range. CREATE
    // frames do not count as calls, and all reverted subtrees are excluded.
    where += ` AND c.block_number<=? AND (c.block_number<? OR EXISTS(
      SELECT 1 FROM evm_history_blocks b WHERE b.chain_id=c.chain_id AND b.height=c.block_number AND b.hash=c.block_hash))
      AND EXISTS(SELECT 1 FROM evm_observations o WHERE o.chain_id=c.chain_id AND o.target=c.address
      AND o.height BETWEEN max(c.block_number,?) AND ? AND o.kind='call'
      AND json_extract(o.body,'$.op') IN ('TX','CALL','CALLCODE','DELEGATECALL','STATICCALL')
      AND json_extract(o.body,'$.success')=1 AND json_extract(o.body,'$.reverted')=0)=?`;
    args.push(
      status.tip,
      status.from_block,
      status.from_block,
      status.tip,
      Number(q_used === true || q_used === 'true')
    );
  }

  // Fetch only the requested projection, even for an empty page at a large
  // offset. The common table keeps the two counts on the same SQL snapshot.
  const rows = db
    .prepare(
      `WITH matching AS MATERIALIZED (
    SELECT c.chain_id,c.address,c.name,c.owner,c.tx_hash,c.block_number,c.block_hash,c.code_hash` +
        where +
        `
  ), page AS (SELECT * FROM matching ORDER BY block_number DESC,address LIMIT ? OFFSET ?)
  SELECT n.total,page.* FROM (SELECT count(*) total FROM matching) n LEFT JOIN page ON 1
  ORDER BY page.block_number DESC,page.address`
    )
    .all(...args, limit, offset);
  return validated({
    total: rows[0].total,
    items: rows[0].address === null ? [] : rows.map(({ total, ...item }) => item),
  });
}
