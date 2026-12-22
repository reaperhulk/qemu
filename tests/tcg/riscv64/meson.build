subdir('system')

tests = []

# Multi arch tests
tests += tcg_tests['multiarch-linux-user']['tests']

tests += {
  'noexec.c': {},
  'test-aes.c': {'qemu_args': ['-cpu', 'rva23u64,zk=on']},
  'test-add-carry.c': {},
  'test-carry-chain.c': {},
  'test-div.c': {},
  'test-fault-regs.c': {},
  'test-low-half.c': {},
  'test-shift-extract.c': {},
  'test-xor-rotate.c': {},
  'test-fcvtmod.c': {
    'cflags': ['-march=rv64imafdc'],
    'qemu_args': ['-cpu', 'rva23u64'],
  },
  'test-jump-state.c': {
    'cflags': ['-pthread'],
    'qemu_args': ['-cpu', 'rva23u64'],
  },
  'test-rotate-fuse.c': {},
  'test-self-loop.c': {'cflags': ['-pthread']},
  'test-noc.S': {
    'cflags': ['-nostdlib'],
    'qemu_args': ['-cpu', 'rv64,c=false'],
  },
}

if 'qemu-riscv64' in emulators
  tcg_tests += {
    'riscv64-linux-user': {
      'cc': 'riscv64-linux-gnu-gcc',
      'cc_alt': ['riscv64-redhat-linux-gnu-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'riscv64',
      'gdb_arch': 'riscv64',
      'qemu': emulators['qemu-riscv64'],
      'tests': tests,
    }
  }
endif
