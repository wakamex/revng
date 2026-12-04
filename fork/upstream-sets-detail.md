# Fork fixes that still apply to rev.ng develop: details

These are small, separable fixes from my fork of [rev.ng](https://rev.ng/) that still apply to `develop` at [`2635af999`](https://github.com/revng/revng/commit/2635af999). For each set but 16 and 17, the set's own FileCheck test fails on that `develop` and passes on the fork; 16 is a speed change covered by existing tests, 17 adds a new pass. I dropped fork fixes whose tests already pass on `develop`. Set 1 is a branch on `develop` ready to open; the others are fork commits (linked) that I'd rebase onto `develop` and open one pull request per set once you pick them. Sizes count lines added and removed.

## Crashes

### 1. `SegregateStackAccesses`

Change: Today, when a returned struct's stack range overlaps the call's stack arguments, the pass aborts. [This branch](https://github.com/wakamex/revng/commit/c318e5bdcdf2fff644decdaa4caaf2e78f139273) handles such a range the way it already handles one it can't resolve: it logs a warning and leaves the returned struct unredirected
Impact: the largest crash class in my runs of rev.ng's mass-testing harness with mass.rev.ng's configuration (300 s, 3.7 GB; per-binary results at [mass.waka.mx](https://mass.waka.mx)): 37 of `develop`'s 55 crashes on 1,574 Ubuntu binaries abort in `SegregateStackAccesses.cpp` (24 at line 190, 13 at line 185), 5 more runs marked as timed out abort there too, and so do 7 of 200 Fedora 45 binaries. With the change none of these 49 runs fails there: all 7 Fedora binaries complete; of the 42 Ubuntu runs, 28 complete, 13 run out of memory and 1 runs past 900 s
Size: 13 code lines, 37 test lines

Set 1 is a safety net. The overlap comes from detect-abi giving the callee return values it doesn't have, so the struct outgrows the caller's storage; in the cases I looked at they're vector registers, from generic-vector helper calls ([#633](https://github.com/revng/revng/issues/633)) and from the registers variadic functions save.

### 2. Clift `FImmediateOp`, C backend

Change: Accept infinite float immediates and print them as `INFINITY` ([`78479a2e0`](https://github.com/wakamex/revng/commit/78479a2e04a451ac7d9b851c7bb5447d1c9da04f))
Impact: `develop` fails Clift verification on an infinite constant; skip it if your floating point work covers it
Size: 61 code lines, 27 test lines

## Wrong C

On each of these, `develop` emits C that computes something different from the binary.

### 3. `enforce-abi` (`PromoteCSVs`)

Change: Pass helper wrappers every CPU-state variable they may write, so ones left unchanged keep their value ([`dde06b0d0`](https://github.com/wakamex/revng/commit/dde06b0d0dc495c6ad039361630df6bd163c0e27))
Impact: `develop`'s C drops the bounds check after a `div`. Calls to non-inlined helpers get longer argument lists
Size: 10 code lines, 43 test lines

### 4. Clift `if-and-combining-with-else`

Change: Join an if nested in an else with `||`, not `&&` ([`7920565f2`](https://github.com/wakamex/revng/commit/7920565f22eb87fe15f5eea9e216dbd12b7ac693))
Impact: `develop` turns `if (!p || *p < *q)` into `if (!p && *p < *q)`, dereferencing only null; Rust's stable sort of 33 or more elements came out wrong
Size: 14 code lines, 60 test lines

### 5. Clift unary cast elimination

Change: Keep the unary operator when moving it inside a cast ([`d16ccfbd2`](https://github.com/wakamex/revng/commit/d16ccfbd2af6f7c6ed428ade999e8324f169e106))
Impact: `develop` prints `~(T) x` and `-(T) x` as `(T) x`
Size: 2 code lines, 43 test lines

### 6. Clift implicit cast elision

Change: Keep a cast that changes signedness for the operator, and print a float/integer bit cast instead of eliding it ([`53e165748`](https://github.com/wakamex/revng/commit/53e1657481a15a3f5410952791200c46cbf6a52f), [`6977770fe`](https://github.com/wakamex/revng/commit/6977770fe8d088799ca42f4cfae01135d2799ab5))
Impact: `develop` prints a signed byte comparison as `(generic8_t) x < (generic8_t) 0`, always false, and converts a float's value where the binary reinterprets its bits
Size: 39 code lines, 77 test lines

### 7. C backend

Change: Print a dereferenced, indexed or offset null pointer with its type, `*(T *) NULL` ([`b66006210`](https://github.com/wakamex/revng/commit/b660062105337ceff9cfba89dad6839900bc211d))
Impact: `develop` prints `*NULL`, which doesn't compile; Fedora 44's `ldconfig` has six of them
Size: 30 code lines, 16 test lines

### 8. Clifter

Change: Sign-extend a 1-bit value to -1 ([`82af8b53b`](https://github.com/wakamex/revng/commit/82af8b53bcb2e4947f167451f226fc552895d534))
Impact: `develop` emits `sbb %rax, %rax` as `return a < b;`, 1 instead of -1
Size: 9 code lines, 26 test lines

### 9. `ExitSSA`

Change: Don't share a variable with an incoming value another edge overwrites while it's still to be read ([`919d212eb`](https://github.com/wakamex/revng/commit/919d212ebfe958eeafa0112c8ba7b200b6a21369))
Impact: 24 of the 120 orderings of 5 elements sorted wrongly in Rust's recovered insertion sort
Size: 64 code lines, 51 test lines

### 10. `ArithmeticToGEP`

Change: Don't take a select of non-pointers, or an offset added to a global, as a GEP base ([`2d96e2622`](https://github.com/wakamex/revng/commit/2d96e26224e891fbb819c937496111e3f2680c50), [`5cc37542f`](https://github.com/wakamex/revng/commit/5cc37542f0c2bd3a9cee6ecac16d6469ffa1e6fe))
Impact: `develop` computes `(cond ? (generic8_t *) 12 : NULL) + address`, undefined when the index is 0, which clang at -O2 folds to one jump target; a loaded offset becomes a table's base
Size: 39 code lines, 45 test lines

### 11. `enforce-abi` (remove exceptional functions)

Change: Turn a call to an exceptional function into `revng_abort`, not `unreachable` ([`031f5e13b`](https://github.com/wakamex/revng/commit/031f5e13b37a83d71428556e7fe6a482cc747390))
Impact: the optimizer deletes the check before a trap, so `if (x == 0) ud2;` becomes the other branch alone
Size: 15 code lines, 31 test lines

### 12. `isolate`

Change: Make an indirect tail call call its target ([`4e2bc548b`](https://github.com/wakamex/revng/commit/4e2bc548b045147b7c712aecd3b6ce1e8959a53e))
Impact: `develop` returns the function pointer instead of calling it
Size: 5 code lines, 45 test lines

### 13. detect-abi

Change: Make a tail jump to an imported function pass what the import's prototype reads ([`172f1cc02`](https://github.com/wakamex/revng/commit/172f1cc023208badbadcd287c22d414443ca2d1d))
Impact: for `void drop(void *p) { free(p); }`, `develop` calls `free(undef, undef, undef, p, undef, undef)`, so `free` gets undef
Size: 18 code lines, 68 test lines

### 14. detect-abi (stack access segregation)

Change: Treat stack accesses through a PHI of equal stack-pointer offsets as direct stack accesses ([`ac511e84e`](https://github.com/wakamex/revng/commit/ac511e84e265f53f6a9b5e4cb2f5d8eb671f458d))
Impact: after a call shared by two paths that pushed stack arguments, `develop` takes the `ret` for a longjmp and marks the function noreturn; the C of Rust's `{:.3}` aborted on every call
Size: 60 code lines, 61 test lines

## Cleaner and faster C emission

### 15. Clift canonicalization

Change: Remove a variable's assignment to itself, and print a string literal plus an in-range constant as the text it points to ([`7e0c1ecf2`](https://github.com/wakamex/revng/commit/7e0c1ecf26293e21c373519f394fdd1c8e30c48c), [`e9bd8d569`](https://github.com/wakamex/revng/commit/e9bd8d5694fe8938adbcac99680677896d3a3720))
Impact: `var_19 = var_19;` disappears; `"helpmdodUSDC-inf" + 8UL` prints as `"USDC-inf"`
Size: 58 code lines, 77 test lines

### 16. Clift `EmitFieldAccesses`

Change: Keep traversal counts for the whole pass instead of rebuilding the cache per access ([`7cc787c73`](https://github.com/wakamex/revng/commit/7cc787c735a36047bf95396940aee73987031ba0))
Impact: speed: on the fork, counting was 33% of C emission on a 110,000-function binary; emitting 1,000 of its functions took 703 s instead of 852 s, with byte-identical C
Size: 49 code lines, covered by existing tests

### 17. new LLVM pass before C emission

Change: Mask `bit_parity` results to the parity bit, the only one QEMU's helper sets, so tests of other flags through it fold ([`ea87eeb9d`](https://github.com/wakamex/revng/commit/ea87eeb9d79e158fc222a76de45de1955ce9d3fe))
Impact: `bit_parity(x) & 0x40` becomes 0; on the fork's emission of [hl-node](https://binaries.hyperliquid.xyz/Mainnet/108/hl-node), `bit_parity` expressions fall from 16,225 to 637
Size: 62 code lines, 41 test lines

### 18. Clift `EmitFieldAccesses`

Change: Count a nested array's offset only in its own parent's element ([`b99577c73`](https://github.com/wakamex/revng/commit/b99577c7366373b1e80c6cb1f9856cb107b502ef))
Impact: from the third level of nested arrays, `develop` reaches the innermost element through a stray `&*`; set 20 needs it
Size: 8 code lines, 99 test lines

## Larger, if useful

### 19. detect-abi, `convert-functions-to-cabi`

Change: Analyze stack probes such as MSVC's `__chkstk` as preserving every register, and keep the ABI's clobbers for functions that read none of the volatile registers they leave untouched ([`6bbc2b4ce`](https://github.com/wakamex/revng/commit/6bbc2b4ce29ed2ace97b7868159ec1e27b8822c2), [`c9e33cd7e`](https://github.com/wakamex/revng/commit/c9e33cd7e72f439a0f0361e2bda90e07c6deba94))
Impact: on wc3, a 125,588-function Windows x86-64 program, 1,406 functions with a frame over a page were marked noreturn and their C stopped at the probe; 564 stay marked with the change
Size: 221 code lines, 119 test lines

### 20. Clift `EmitFieldAccesses`

Change: Walk only the traversals that cover an access, each type once per offset and depth ([`5d64dbcb0`](https://github.com/wakamex/revng/commit/5d64dbcb06536323028d24244f91b6e88f79feb2), [`e190172a1`](https://github.com/wakamex/revng/commit/e190172a1f9efb0ea778d5f0b711ca53bf86ebf7), [`ef6e89198`](https://github.com/wakamex/revng/commit/ef6e89198981587b4f729ad5c734577ce3cf4025))
Impact: unions sharing members made the walk exponential: 17 hours and 121 GB on hl-node; needs set 18
Size: 778 code lines, 248 test lines

