# String Reader Migration Status

`string_reader.c` currently contains two parallel implementations of the macro
string-reading machinery:

1. **New family** — `StrRead_*` functions (top of the file, under the
   `// new code:` comment), built around a `string_reader_context_t` struct.
2. **Old family** — `Macros_ConsumeCharOfString` and friends (under the
   `// existing code:` comment), using loose `stringOffset` / `index` /
   `subIndex` pointers.

Both families are **active code**. The migration is in progress: the new
family has exactly one call site, everything else still uses the old one.

## Why the migration exists

The old string-variable indexing (`consumeExpressionCharOfString` /
`consumeCharOfTemplate`) re-scans a string from offset 0 on every character
access (`for (i = 0; i < *idx + 2 && c2; i++)`), i.e. O(n²) behavior. The new
`StrRead_consumeExpressionCharOfString` indexes directly into the string
segment via `StringRefToSegment` — O(1) per character. The new family also
adds `StringType_Verbatim` support (unquoted, no escapes/expansions) which
the old API does not have.

## Call sites

### Old `Macros_*` family (public API in `string_reader.h`)

| Caller | Functions used |
| --- | --- |
| `host_connection.c` | `Macros_CompareStringToken` |
| `macros/commands.c` | `Macros_ConsumeStringToken`, `Macros_ConsumeCharOfString` |
| `macros/scancode_commands.c` | `Macros_ConsumeCharOfString` |
| `macros/status_buffer.c` | `Macros_ConsumeCharOfString` |
| `macros/vars.c` | `Macros_CompareStringRefs`, `Macros_CompareStringToken` (indirect), `Macros_ConsumeStringToken`, `Macros_ConsumeCharOfString` |
| inside `string_reader.c` | old `consumeExpressionCharOfString` builds on `Macros_ConsumeCharOfString` |

### New `StrRead_*` family (public API in `string_reader.h`)

| Caller | Functions used |
| --- | --- |
| `macros/display.c` (`consumeDisplayString`) | `StrRead_InitContext`, `StrRead_ConsumeCharOfString` |

All other `StrRead_*` functions are `static` and only reachable from within
the new family.

## Duplicated code pairs

Near-identical functions that would collapse if the old family were replaced
by thin wrappers (or deleted after migrating the call sites):

| New (`StrRead_*`) | Old (`Macros_*`) | Notes |
| --- | --- | --- |
| `StrRead_consumeExpressionChar` | `consumeExpressionChar` | ~95% identical, including the same `TRY_EXPAND_TEMPLATE` TODO comment and the `Macros_ConsumeAnyValue` type switch |
| `StrRead_tryConsumeAnotherStringLiteral` | `tryConsumeAnotherStringLiteral` | Same logic; end-of-input check differs (`at >= ctx->end` vs `a == aEnd`) |
| `StrRead_ConsumeCharInString` | `Macros_ConsumeCharInString` | ~100 lines each; same escape handling, same verbatim error message string; escape boundary check differs (`at+1 >= ctx->end` vs `at+1 == ctx->end`) |
| `StrRead_ConsumeCharOfString` | `Macros_ConsumeCharOfString` | Same skeleton; new one adds the `Verbatim` branch |
| — | `consumeCharOfTemplate` / `consumeExpressionCharOfString` | Identical to *each other* (same lookahead loop); the new family has no counterpart, using O(1) segment indexing instead |
| — | `Macros_CompareStringRefs` / `Macros_CompareStringToken` | Milder duplication: same compare-until-end loop, different second source |

Shared (correctly non-duplicated) helpers used by both families:
`consumeExpressionCharOfInt`, `consumeExpressionCharOfFloat`,
`consumeExpressionCharOfBool`.

## Behavioral drift between the twins

Because both paths are live, the same macro string can be parsed by slightly
different code depending on context — e.g. display strings go through the new
path, while conditions in `vars.c` go through the old one.

### Bounds checks — drift is intentional, keep as-is

The new family uses `>=` bounds checks (`at >= ctx->end` in
`StrRead_tryConsumeAnotherStringLiteral`, `at+1 >= ctx->end` in
`StrRead_ConsumeCharInString`) where the old family uses `==`
(`a == aEnd`, `at+1 == ctx->end`). **This drift is on purpose**: the `>=`
variants make the new code safe against accidental pointer overruns (the old
`==` checks assume `at` never leaps past `end`, which the offset arithmetic
makes possible). Do not "fix" the old family to match; keep the new forms.

### Quirks in the new O(1) string indexing — to be fixed

`StrRead_consumeExpressionCharOfString` deviates from the old semantics in
ways that need addressing before/while migrating the remaining call sites:

1. **Index past end-of-string resets to 0** — the old path returned `'\0'`
   and kept the index; the new one resets `*idx` to 0 when `*idx >= len`, so
   iteration wraps around to the first character. Callers that keep reading
   past the end will loop instead of terminating.
2. **Embedded NUL resets the index instead of terminating cleanly** — the
   old path returned the NUL and kept advancing; the new one resets
   `*subIndex` to 0 on an embedded NUL.
3. **(Related, pre-existing in both paths)** `consumeExpressionCharOfInt` /
   `consumeExpressionCharOfFloat` read `buffer[*idx + 1]` unconditionally,
   which reads one byte past the end of the buffer when `*idx == 0`. Also
   `consumeExpressionCharOfFloat` drops the minus sign of negative floats.
   These are not caused by the O(1) change but should be fixed alongside.

## Escape/expansion parity for the new O(1) path — plan

The old path evaluated `$name:any` by running the variable's *raw source
text* through `Macros_ConsumeCharOfString` (escapes + nested `$`-expansions
re-evaluated per character, via a `CreateStringRefContext` context over the
raw buffer). The new path indexes the segment from `StringRefToSegment`
directly, so raw source characters are returned literally with **no
re-evaluation**.

**Important correction**: `AppliedUserConfigBuffer` does NOT contain
pre-expanded text. It is a view over `validatedUserConfig` — the raw,
unexpanded config text (`config_globals.c`). Expansion in this firmware is
lazy and read-time only: the string reader creates a copied parser context
at a `$`, evaluates the expression on the fly
(`Macros_ConsumeAnyValue`), and pops the context; nothing is ever written
back into the config buffer. So the O(1) path genuinely skips the
escape/expansion step — it is not equivalent to the old path for variables
whose text contains escapes or nested `$` references.

**Can parity be kept with O(1) access? Not by direct indexing alone.**
Options:

1. **Expansion cache**: evaluate a string variable once into a scratch
   buffer (resolving escapes/expansions), then index that buffer O(1).
   Cost: one scratch buffer + cache invalidation when the variable changes.
2. **Restricted `:any` semantics**: define that `:any` returns raw source
   characters, and require expansions only at specific points (this is what
   the `TRY_EXPAND_TEMPLATE` TODO in both `consumeExpressionChar` variants
   hints at). Cheaper, but a semantic change vs. the old path.

### Design constraint: memory over CPU

This firmware runs under extreme condensed memory conditions: no
malloc/free, every buffer statically allocated, and static allocations kept
minimal to fit the small target memory. The existing design consistently
trades CPU time for RAM:

- Strings are never copied — `string_ref_t` is a 3-byte offset+len
  reference into the single config buffer; expansion results live only in
  small fixed stack buffers.
- The fixed-size `parserContextStack` with `nestingBound` guards replaces
  dynamic state / unbounded recursion; context copies are stack-local
  structs.
- The old O(n²) re-parse-per-character `$name:any` path is a deliberate
  CPU-for-RAM trade: caching would need a worst-case-sized scratch buffer,
  so the author re-parses instead.

The new O(1) segment-indexing path fits this philosophy (zero allocation).
An earlier revision of this doc preferred option 2 (restricted `:any`
semantics) on memory grounds — but see the next section: the intended
user-facing semantics for `setVar` chains make raw-source `:any` output
unacceptable. (A further revision proposed a fixed interpolation working
buffer; that was also retracted — see "No interpolation buffer needed"
below.)

## Intended interpolation semantics (design intent)

A string variable's value is its **fully recursively interpolated text**.
References (`string_ref_t`) are lazy storage only; interpolation happens at
every read. Concretely, given:

```
setVar x "a string"
setVar y "another string containing $x"
setVar z "the final result is $y and nothing else."
write $z
```

`setVar` does NOT eagerly interpolate — `Macros_ProcessSetVarCommand`
(`vars.c`) copies the reference (`dst->asStringRef = src.asStringRef`), so
`$y`'s ref still points at the raw source `another string containing $x`.
The user expectation is that reading `$z` yields
`the final result is another string containing a string and nothing else.`,
i.e. it must *feel* as if each `setVar` allocated an interpolated copy.

This is only satisfied if **every read path re-interpolates recursively at
read time**. The old `Macros_ConsumeCharOfString`-based path does this
natively (it re-parses raw source through the string machinery). The new
O(1) `StringRefToSegment` path does NOT — it returns raw source characters
without re-entering the parser, so `write $z` (with the example above)
prints `the final result is $y and nothing else.` instead of
`the final result is another string containing a string and nothing
else.`. **This makes the raw-source `:any` behavior (option 2) semantically
wrong for string variables**, not merely a quirk to patch.

**No interpolation buffer is needed.** Every consumer of strings is
naturally a one-character-at-a-time sink (`Macros_DispatchText` types one
scancode per call, `setStatusStringInterpolated` appends one char,
`consumeDisplayString` copies one char, `Macros_SerializeVar` copies one
char, `Macros_CompareStringRefs` compares one char). Nobody needs the whole
string materialized. The old path already streams recursive expansions
perfectly: on `$` it pushes a nested context, evaluates, and the caller just
receives the next character — recursion rides the existing context stack
with zero extra memory. The "feels allocated" behavior is achievable
without ever assembling the result. (An earlier revision of this doc proposed
a fixed interpolation working buffer; that was unnecessary and has been
removed.)

### Streaming recursion: the real migration insight

The gap between the two paths is NOT "O(1) vs O(n²)" — it is **"the new path
bypasses the recursive expansion machinery entirely."**  
`StringRefToSegment` + direct indexing reads raw bytes and never re-enters the string parser, so
nested `$` refs are never expanded. The old path's cost is not a bug; it is
the price of streaming recursion.

A streaming cursor over a segment that re-enters the parser at `$` gives:

- Correct recursive expansion (same as the old path).
- O(n) total per full read instead of O(n²) — advance a cursor rather than
  re-scanning from offset 0 each time.
- Zero extra memory — the cursor is a few stack locals; recursion rides the
  existing context stack (`PushParserContext` already guards against stack
  overflow at `PARSER_CONTEXT_STACK_SIZE`, so cycles are caught).

The only thing genuinely lost is **random access** (`$var:3` = "third
character"). Investigation of the codebase found **no user-facing random
access into string variable values**:

- The `.N` notation in the language (`$queuedKeyId.N`, `$macroArg.N`,
  `$leds.brightness`, `$uhk.name`) indexes *collections/properties*, resolved
  via `ConsumeToken` + `ConsumeInt` returning a discrete value — never
  slices a string by character position.
- There is no `string[N]` / `string[N:M]` slice syntax, no `substr`/`charAt`
  helper, and no "nth character of a string" function anywhere in the parser.
- The index parameter in `consumeExpressionCharOfString` /
  `StrRead_consumeExpressionCharOfString` is the reader's own sequential
  `subIndex` cursor (incremented by 1 per call during expansion), never set
  arbitrarily by a caller — sequential-by-construction despite the index form.

Therefore the O(1) direct-indexing strategy can be **dropped entirely** and
replaced by the streaming cursor. The migration becomes much simpler — no
buffer, no depth-limit design, no `macro_state_t` changes — with no loss of
any real feature.

### The three expansion cases and the type model

**The type system is a trust ladder: the type declares how much of the
parser the argument content gets to invoke.**

| Tier | Types | What the content is | Parser involvement |
| --- | --- | --- | --- |
| **Literal** | `:int`, `:float`, `:bool`, `:string`, `:keyId`, `:scancode` | Data, used as-is | None — parsed once as its type, never re-entered |
| **Interpolated** | `:any` | Data that may contain references | Variables expanded recursively, but the result is still data — never executed as commands |
| **Executable** | `:template` | Macro text | Fully parsed and executed — values *and* commands |

This makes injection an explicit, opt-in decision: `:string` guarantees
Agent-entered values can never expand into anything; `:any` guarantees
interpolation but never execution; only `:template` admits command execution,
chosen knowingly by the macro author. This is strictly better than the
current `&`-prefix hack, where the expansion trigger is a syntax accident at
the call site rather than a declared property of the argument. (The existing
`consumeWhite` TODO already worries about "possible command injection
vulnerability" from template expansion in whitespace — the type system turns
that worry into a contract.)

The taxonomy also matches the existing implementation:
`MacroArgType_Int/Float/Bool/String/KeyId/ScanCode` are strict today,
`MacroArgType_Any` expands as a value, and `TRY_EXPAND_TEMPLATE` /
`expandArgumentInplace` is the prototype of `:template`. Note the boundary
between `:any` and `:template` also dictates implementation strategy:
`:any` can stay fully streaming (value consumption), while `:template` needs
the persistent-context machinery (parser-level insertion).

1. **`setVar` chains** — need full recursive interpolation at read time,
   streamed. Raw-source output is not acceptable; the streaming-cursor
   approach above satisfies this.
2. **`$macroArg.*` as a value** — type-driven, already implemented in
   `vars.c` (`consumeDollarExpression`):
   - `MacroArgType_String` → `consumeStringVerbatim` (verbatim, no
     expansion). Deliberate, per code comment. Macro args are user-entered
     in the Agent config UI, so defaulting to no-expansion protects users
     whose literal text contains `$`.
   - `MacroArgType_Any` → full recursive expansion as a **value**, streamed.
     The macro author opts in by declaring `:any`, and documents intended
     usage for macro users.
3. **`$macroArg.*` as context** — a new `:template` type. Expansion happens
   at the **parser level**, not as a value: the arg text is inserted as an
   additional parser context and fully parsed, so it can span multiple
   values, a command, or a whole command line. This is exactly
   `TRY_EXPAND_TEMPLATE` / `expandArgumentInplace` behavior, expressed as a
   type instead of the `&`-prefix hack. Long-term goal: replace
   `TRY_EXPAND_TEMPLATE` with `$macroArg.n` of type `template`.

   The `#if 0` block in `vars.c` shows the author already tried
   `PushParserContext(ctx, str.start, str.start, str.end)` followed by
   `consumeValue(ctx)` and hit firmware crashes. The intent was to replicate
   the working `&macroArg` path (`TryExpandMacroTemplateOnce` at the start of
   `consumeValue`) using `$macroArg` syntax instead of the `&` prefix.

   **The "leaking" context is by design, not a bug.** A template expansion
   is meant to push a context that persists across *multiple* parser calls,
   because a template can expand to more than one value, or even several
   commands / parts of commands. Example: `commandWithTwoValues
   &macroArg.twoValues` — the parser reaches the first `consumeValue()`, the
   template expands and is pushed, the first value is parsed and the first
   `consumeValue()` returns, but the *remaining* template context stays on the
   context stack. The command's parser then calls the second
   `consumeValue()`, which continues parsing in the still-pushed template
   context, reads the second value, reaches the end of the template text, and
   `isEnd()` pops — returning the parser to the original context to read the
   next command. The pop is therefore **lazy and exhaustion-driven** (via
   `isEnd()` in `str_utils.c`), *not* tied to any single function returning.
   The `consumeWhite` comment in `str_utils.c` documents this explicitly:
   *"isEnd() may pop an exhausted parser context (e.g. an expandCodes/template
   expansion), moving ctx->at to the parent's next token."*

   So the correct model for `:template` is: **push the template context and
   let it persist; do NOT pop it when the first value is consumed.** Popping
   eagerly (as an earlier revision of this doc suggested) would truncate
   multi-value / multi-command templates after the first value. The pop must
   happen only when the template text is exhausted, via the existing
   `isEnd()` auto-pop.

   The crashes the author hit are therefore NOT explained by "the push was
   unbalanced" — that is the intended behavior. The remaining open question
   is what specifically caused the crashes in the `#if 0` attempt (it predates
   the current context-stack guards and may have been fixed since). Candidate
   hazards to check when implementing `:template`:
   - **Argument text lives outside `AppliedUserConfigBuffer`** (PlayMacro
     action data entered in Agent, per the `ParseMacroArgument` comment), so
     any code assuming the context text is in the config buffer will misread.
   - **The context stack is a single global static shared across macro
     slots**; the scheduler interleaves macros, so a context pushed by one
     macro must be popped by the same macro's parsing pass, or the wrong
     macro's context gets restored.
   - **`nestingBound` must allow the template context to survive across the
     command's multiple `consumeValue()` calls** without being popped too
     early, while still catching genuine runaway recursion via the
     `PushParserContext` stack-overflow guard.

**Decision: no one-level "in between" type.** A single-level type sits in an
awkward middle — not safe-by-default like `:string`, not fully useful like
`:any` — and users who need `$y` inside a value almost always need
*transitive* expansion (the `$z`→`$y`→`$x` chain proves it), so one level
would yield confusing half-expanded strings. Fewer types also means less
surface in the Agent UI, less parsing code, and less to document. Keep two
value types (`:string`, `:any`) plus one context type (`:template`).

### Complete consumer taxonomy for string values

The invariant is: **any consumer of a string value must see the fully
expanded text** — by streaming it character-by-character (the shortcut path
is a documented exception, see Category B). Consumers fall into three
categories:

**Category A — stream the string character-by-character** (the streaming
cursor solves these with zero memory):

| Consumer | Location |
| --- | --- |
| `write` → `Macros_DispatchText` | `scancode_commands.c` |
| `setStatus` → `setStatusStringInterpolated` | `status_buffer.c` |
| display strings → `consumeDisplayString` | `display.c` |
| `Macros_SerializeVar` (string branch) | `vars.c` |
| `Macros_CompareStringRefs` / `CompareStringToken` | `string_reader.c` |

**Category B — consume the string as a value, then re-parse it**:

- **`tapKey`/shortcut with `$macroArg`** (`scancode_commands.c`):
  calls `Macros_ConsumeString(ctx)` to get a `string_segment_t`, then re-parses
  that segment with `MacroShortcutParser_Parse` / `decodeKeyAndConsume`.
  **Accepted exception — the raw segment is fine here.** The call-site comment
  states this path exists for `$macroArg.*` of type `:scancode` ("modded
  scancode"), i.e. literal scancode strings entered in the Agent UI — the same
  "user-entered value stays literal" rationale as `:string`. There is no
  realistic scenario where a scancode string would be produced by
  interpolating other strings, so no expansion is needed and the shortcut
  parser can keep consuming the raw segment.
  *Note for future refinement:* if a use case for expanded shortcuts ever
  arises, the fix would be to let the shortcut parser consume the variable
  through a recursive context instead of materializing a segment (keeps the
  no-allocation design).
- **`computeStringEqOperation`** (`vars.c`): compares two string refs via
  `Macros_CompareStringRefs`. Streams (Category A), so covered — but it
  must stream-expand **both** sides; comparing raw refs gives wrong results
  for indirection. Counterexample: `setVar x "ABC"` / `setVar a "$x"` /
  `setVar b "ABC"` — raw comparison says `$a == $b` is false, expanded
  comparison (the intended semantics, and the current old-path behavior)
  says true. Note the implication only holds one way: raw-identical ⇒
  expanded-identical, but expanded-identical ⇏ raw-identical. Expanding is
  also required for design consistency: a variable's value IS its
  interpolated text, so `==` must compare values, not storage. Cycles
  (`$a`→`$b`→`$a`) are caught by the existing context-stack guard.

**Category C — reject strings entirely** (no expansion concern, unaffected):

- Arithmetic on strings → error ("Arithmetic operations are not supported for
  strings", `vars.c`)
- String→int/float/bool coercion → error (`vars.c` `coalesceType`)
- `negate` on string → error (`vars.c`)
- `min`/`max` → numeric only

The streaming cursor covers Category A. `computeStringEqOperation` streams
too (Category B). The shortcut path is a deliberate raw-segment exception
(`:scancode`-type macro args only — user-entered values stay literal).

### What still needs to change (locations)

1. `right/src/macros/string_reader.c` —
   `StrRead_consumeExpressionCharOfString`: replace the O(1) direct indexing
   with a streaming cursor that re-enters the parser at `$` (see "Streaming
   recursion" above). This removes quirks 1 and 2 automatically (the cursor
   replaces the indexing that caused them).
2. `right/src/macros/string_reader.c` —
   `consumeExpressionCharOfInt` / `consumeExpressionCharOfFloat`: fix the
   `buffer[*idx + 1]` one-past-end read and the negative-float sign **in the
   new path only**; the old path is deleted eventually and is not worth
   fixing.
3. `right/src/macros/vars.c` — introduce the `:template` argument type
   (`MacroArgType_Template`) and route `TRY_EXPAND_TEMPLATE` through it,
   reusing `expandArgumentInplace`'s push-and-persist lifecycle.
4. Verify `$var:any` output between old and new paths for variables holding
   text with escapes (`\"`, `\n`) and nested `$other` references, using the
   `setVar` chain example above as the acceptance test.

## Remaining migration work

1. Move the ~6 external call sites listed above to the `StrRead_*` API
   (each needs a `string_reader_context_t` initialized via
   `StrRead_InitContext`).
2. Verify behavior parity, especially the bounds-check and verbatim
   differences above.
3. Delete the old family (`Macros_ConsumeCharOfString`,
   `Macros_ConsumeCharInString`, `tryConsumeAnotherStringLiteral`,
   `consumeExpressionChar`, `consumeCharOfTemplate`,
   `consumeExpressionCharOfString`) and remove it from `string_reader.h`.

## Implementation plan (phased)

Ordering principle: rewrite internals → migrate incrementally with test
coverage → add the new feature. Test infrastructure: `right/src/test_suite/`
(incl. `test_macros.c`, `test_parser_benevolence.c`) plus the `test()` harness
in `vars.c`.

### Phase 0 — Baseline characterization tests (before touching code)

Capture current behavior as tests, run against the **old path** (they must
pass via `Macros_ConsumeCharOfString`), so phase 1 has a fixed target:

- The `setVar x/y/z` chain example (acceptance test).
- `$var:any` with escapes (`\"`, `\n`) and nested `$other` references.
- The `computeStringEqOperation` counterexample (`$a == $b` via indirection).
- Edge cases: empty strings, index-past-end, current quirks 1+2 behavior
  (so the changes in phase 1 are documented, not silent).

### Phase 1 — Streaming cursor in the StrRead path

Replace `StrRead_consumeExpressionCharOfString`'s O(1) direct indexing with a
streaming cursor that re-enters the parser at `$` (recursion via the existing
context stack). Because the old family still exists in this phase, add a
temporary **dual-run cross-check**: run both paths over the same inputs and
diff the output — the old path is the reference semantics for everything
except the accepted `:any` gap.

Quirk fixes are done **in the new path only** (the old path is deleted
eventually, so it is not worth fixing):

- Quirks 1+2 (reset semantics) disappear automatically — the streaming cursor
  replaces the O(1) indexing that caused them.
- `consumeExpressionCharOfInt` / `consumeExpressionCharOfFloat`: fix the
  `buffer[*idx + 1]` one-past-end read and the negative-float sign in the
  new path's usage; leave the old path's copies untouched.

Separate small commit for the int/float fixes (bug fixes, not migration
work). Exit criterion: streaming cursor passes the phase-0 baseline and the
dual-run diff on all test inputs.

### Phase 2 — Call-site migration, one site per commit

Risk-ascending order; each site in its own commit so any failure is
bisectable:

1. `consumeDisplayString` — already migrated; confirm it passes the baseline
   (it is the canary).
2. `setStatusStringInterpolated` — simple loop-until-NUL sink.
3. `Macros_SerializeVar` string branch — simple sink, user-visible output.
4. `Macros_CompareStringRefs` / `CompareStringToken` — must stream-expand
   both sides (guarded by the phase-0 counterexample test).
5. `Macros_DispatchText` — the hard one (resumable state across invocations,
   `dispatchData` in `macro_state_t`); do it last.

The shortcut/`tapKey` path stays on raw segments (accepted exception) — add a
code comment at migration time so it is not "fixed" later.
Exit criterion: all call sites migrated, old family has zero external
callers, full test suite green.

### Phase 2.5 — Delete the old family

Do not let it linger: once phase 2 is green, delete `Macros_ConsumeCharOfString`,
`Macros_ConsumeCharInString`, `tryConsumeAnotherStringLiteral`,
`consumeExpressionChar`, `consumeCharOfTemplate`,
`consumeExpressionCharOfString` and their header declarations, while the test
suite is still green (this is what prevents regressions from hiding).

### Phase 3 — `:template` argument type

Split into sub-steps (riskiest phase — parser-level execution with
persistent contexts):

- **3a**: Add `MacroArgType_Template` to the enum + Agent-side declaration
  support (the type must be selectable in the config UI before firmware can
  use it).
- **3b**: Implement `$macroArg.n` template consumption reusing
  `expandArgumentInplace`'s push-and-persist lifecycle. Test multi-value
  templates (the `commandWithTwoValues &macroArg.twoValues` pattern),
  multi-command templates, and cycle detection (the stack-overflow guard must
  fire cleanly, not crash). The `#if 0` crash investigation belongs here —
  candidate hazards listed under "The three expansion cases" above.
- **3c**: Migrate `TRY_EXPAND_TEMPLATE` call sites to the new mechanism,
  then remove the `&`-prefix hack.

Phase 3 is deliberately last: it lands on a clean single-family codebase,
which is much easier to debug. The `&macroArg` path already proves the
persistent-context lifecycle works, so no design risk is expected to leak
back into phases 1–2.