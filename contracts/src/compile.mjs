import { execFile } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { id } from 'ethers';
import { address, check, fields, integer, object, problem, text } from './input.mjs';

export const compilers = ['0.8.26', '0.8.28', '0.8.29', '0.8.30'];
const childPath = fileURLToPath(new URL('./solc-child.cjs', import.meta.url));
const modulesPath = fileURLToPath(new URL('../node_modules', import.meta.url));

function validName(name) {
  text(name, 'source unit', 256);
  check(
    !name.startsWith('/') &&
      !/[\\:]/.test(name) &&
      name
        .split('/')
        .every((part) => part && !['.', '..', '__proto__', 'prototype', 'constructor'].includes(part)),
    'Source units must use relative virtual paths'
  );
}

function compileIsolated(input, compiler, image, signal) {
  return new Promise((resolve, reject) => {
    const args = [
      '--experimental-permission',
      '--allow-fs-read=' + childPath,
      '--allow-fs-read=' + modulesPath,
      '--max-old-space-size=320',
      childPath,
      compiler,
    ];
    const containerArgs = [
      'run',
      '--rm',
      '--pull=never',
      '--network=none',
      '--read-only',
      '--log-driver=none',
      '--ulimit=nofile=64:64',
      '--cap-drop=ALL',
      '--security-opt=no-new-privileges',
      '--pids-limit=32',
      '--user=65534:65534',
      '--memory=512m',
      '--memory-swap=512m',
      '--cpus=1',
      '-i',
      image,
      'timeout',
      '28',
      'node',
      '--max-old-space-size=320',
      '/worker/src/solc-child.cjs',
      compiler,
    ];
    const child = execFile(
      image ? 'docker' : process.execPath,
      image ? containerArgs : args,
      {
        timeout: 30000,
        signal,
        killSignal: 'SIGKILL',
        maxBuffer: 8 * 1024 * 1024,
        env: image
          ? { PATH: process.env.PATH, HOME: '/nonexistent', DOCKER_HOST: 'unix:///var/run/docker.sock' }
          : {},
        cwd: modulesPath,
      },
      (error, stdout) => {
        if (error) {
          reject(
            problem(
              error.killed ? 504 : 422,
              'compiler_failure',
              'Compiler failed or exceeded its time, output or memory limit'
            )
          );
          return;
        }
        try {
          resolve(JSON.parse(stdout));
        } catch {
          reject(problem(422, 'compiler_failure', 'No compiler result'));
        }
      }
    );
    child.stdin.on('error', () => {}); // The callback handles early exits.
    child.stdin.end(JSON.stringify(input));
  });
}

export async function compile(request, { image, immutableReferences = false, signal } = {}) {
  if (image !== undefined)
    check(/^sha256:[0-9a-f]{64}$/.test(image), 'Expected a pinned local compiler image');
  fields(request, [
    'sources',
    'entry',
    'contract',
    'compiler',
    'optimizer',
    'runs',
    'via_ir',
    'evm_version',
    'libraries',
  ]);
  const {
    entry,
    contract,
    compiler = '0.8.30',
    optimizer = true,
    runs = 200,
    via_ir = false,
    evm_version = 'shanghai',
    libraries = {},
  } = request;
  validName(entry);
  text(contract, 'contract');
  check(/^[A-Za-z_$][A-Za-z0-9_$]*$/.test(contract), 'Expected Solidity contract name');
  check(compilers.includes(compiler), 'Unsupported compiler version');
  check(typeof optimizer === 'boolean' && typeof via_ir === 'boolean', 'Invalid compiler flags');
  check(['paris', 'shanghai', 'cancun'].includes(evm_version), 'Unsupported EVM version');
  integer(runs, 'runs', 0, 1000000);
  const units = Object.entries(object(request.sources, 'sources'));
  check(units.length <= 128 && Object.hasOwn(request.sources, entry), 'Expected entry in up to 128 units');
  const sources = Object.create(null),
    source_hashes = Object.create(null);
  let size = 0;
  for (const [name, content] of units.sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0))) {
    validName(name);
    check(typeof content === 'string', 'Source content must be a string');
    size += Buffer.byteLength(content);
    if (size > 1048576) throw problem(413, 'too_large', 'Sources exceed 1 MiB');
    sources[name] = { content };
    source_hashes[name] = id(content);
  }
  for (const [unit, libs] of Object.entries(object(libraries, 'libraries'))) {
    validName(unit);
    check(Object.hasOwn(sources, unit), 'Unknown library source unit');
    for (const [name, location] of Object.entries(object(libs, 'libraries'))) {
      text(name, 'library');
      address(location);
    }
  }
  const input = {
    language: 'Solidity',
    sources,
    settings: {
      evmVersion: evm_version,
      viaIR: via_ir,
      optimizer: { enabled: optimizer, runs },
      libraries,
      outputSelection: {
        [entry]: {
          [contract]: [
            'abi',
            'evm.bytecode.object',
            'evm.deployedBytecode.object',
            ...(immutableReferences ? ['evm.deployedBytecode.immutableReferences'] : []),
          ],
        },
      },
    },
  };
  const out = await compileIsolated(input, compiler, image, signal);
  const errors = out.errors ?? [];
  // Do not echo source excerpts from a container that accepts third-party input.
  const diagnostic = (e) =>
    [e.severity, e.type, e.errorCode]
      .filter((x) => typeof x === 'string' && /^[A-Za-z0-9_]{1,48}$/.test(x))
      .join(' ');
  const fatal = errors.filter((e) => e.severity === 'error');
  if (fatal.length)
    throw problem(422, 'compilation_error', fatal.slice(0, 4).map(diagnostic).join('\n').slice(0, 4096));
  const compiled = out.contracts?.[entry]?.[contract];
  const creation = compiled?.evm?.bytecode?.object;
  if (!creation || !/^[0-9a-f]+$/i.test(creation)) {
    throw problem(422, 'no_bytecode', 'Select a concrete contract and supply linked library addresses');
  }
  const artifact = {
    compiler,
    abi: compiled.abi,
    bytecode: '0x' + creation,
    runtime_template: '0x' + compiled.evm.deployedBytecode.object,
    source_hashes,
  };
  return {
    ...artifact,
    ...(immutableReferences
      ? { immutable_references: compiled.evm.deployedBytecode.immutableReferences ?? {} }
      : {}),
    artifact_hash: id(JSON.stringify(artifact)),
    warnings: errors.slice(0, 16).map((e) => diagnostic(e).slice(0, 2048)),
  };
}
