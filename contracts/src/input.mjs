import { Fragment, getAddress, Interface, isHexString } from 'ethers';

export function problem(status, code, message) {
  return Object.assign(new Error(message), { status, code });
}

export function check(value, message, code = 'invalid_request') {
  if (!value) throw problem(400, code, message);
}

export function object(input, name) {
  check(input && typeof input === 'object' && !Array.isArray(input), name + ' must be an object');
  return input;
}

export function fields(input, allowed) {
  object(input, 'body');
  for (const key of Object.keys(input)) check(allowed.includes(key), 'Unknown field: ' + key.slice(0, 100));
}

export function integer(n, label, min = 0, max = Number.MAX_SAFE_INTEGER) {
  check(Number.isSafeInteger(n) && n >= min && n <= max, 'Invalid ' + label);
  return n;
}

export function uint(s, name = 'value') {
  check(
    typeof s === 'string' && /^(0|[1-9][0-9]{0,77})$/.test(s) && BigInt(s) < 1n << 256n,
    name + ' must be a uint256 in decimal notation',
  );
  return BigInt(s);
}

export function address(value) {
  try {
    if (typeof value === 'string' && /^0x[0-9a-fA-F]{40}$/.test(value))
      return getAddress(value).toLowerCase();
  } catch {
    /* Invalid checksum. */
  }
  throw problem(400, 'invalid_address', 'Expected a 20-byte Ethereum address');
}

export function hash(value, key = 'hash') {
  check(typeof value === 'string' && isHexString(value, 32), 'Invalid ' + key);
  return value.toLowerCase();
}

export function bytes(value, maxLength, key = 'data') {
  check(typeof value === 'string' && isHexString(value, true) && value.length > 2, 'Invalid ' + key);
  if (value.length > 2 + maxLength * 2) throw problem(413, 'too_large', key + ' exceeds limit');
  return value.toLowerCase();
}

export function text(value, name, size = 128) {
  check(
    typeof value === 'string' &&
      value.trim() === value &&
      value.length > 0 &&
      value.length <= size &&
      !/[\x00-\x1f\x7f]/.test(value),
    'Invalid ' + name,
  );
  return value;
}

export function abiOf(abi) {
  check(Array.isArray(abi) && abi.length <= 2048, 'Expected ABI array');
  for (const item of abi) {
    object(item, 'ABI item');
    check(
      ['function', 'event', 'constructor', 'fallback', 'receive', 'error'].includes(item.type),
      'Unexpected ABI fragment',
    );
  }
  try {
    // ethers v6 ConstructorFragment reads the legacy payable property.
    const fragments = abi.map((item) =>
      Fragment.from(
        item.type === 'constructor' && item.stateMutability
          ? { ...item, payable: item.stateMutability === 'payable' }
          : item,
      ),
    );
    if (fragments.filter((f) => f.type === 'constructor').length > 1) throw Error();
    const iface = new Interface(fragments);
    if (iface.fragments.length !== abi.length) throw Error();
    return iface;
  } catch {
    throw problem(400, 'invalid_abi', 'Invalid Solidity ABI');
  }
}

// A string such as "false" is truthy in JavaScript. Reject implicit conversions
// before encoding, including inside arrays and named tuples.
function checkValue(param, value) {
  if (param.isArray()) {
    if (!Array.isArray(value)) throw Error();
    for (const entry of value) checkValue(param.arrayChildren, entry);
  } else if (param.isTuple()) {
    if (!value || typeof value !== 'object' || Object.keys(value).length !== param.components.length)
      throw Error();
    param.components.forEach((field, index) => {
      const key = Array.isArray(value) ? index : field.name;
      if (!Object.hasOwn(value, key)) throw Error();
      checkValue(field, value[key]);
    });
  } else if (param.type === 'bool' && typeof value !== 'boolean') {
    throw Error();
  } else if (/^u?int/.test(param.type) && typeof value !== 'string' && !Number.isSafeInteger(value)) {
    throw Error();
  }
}

export function encode(iface, method, args, value, creation = false) {
  check(Array.isArray(args), 'args must be an array');
  if (!creation) text(method, 'method', 2048);
  try {
    const fragment = creation ? iface.deploy : iface.getFunction(method);
    if (!fragment || (value && !fragment.payable) || fragment.inputs.length !== args.length) throw Error();
    if (!creation && method !== fragment.name && method !== fragment.format('sighash')) throw Error();
    fragment.inputs.forEach((param, index) => checkValue(param, args[index]));
    const data = creation ? iface.encodeDeploy(args) : iface.encodeFunctionData(fragment, args);
    return { fragment, data };
  } catch {
    throw problem(
      400,
      'invalid_arguments',
      'Check full method signature, ABI, typed arguments and payable value',
    );
  }
}

export function decimalJSON(_key, v) {
  return typeof v === 'bigint' ? v.toString() : v;
}
