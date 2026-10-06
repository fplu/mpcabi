# Writing rules for mpcabi docs and comments

These rules apply to every Markdown page, code comment and script message that is edited.

## Remove (typical machine-written filler)

1. Boilerplate Doxygen that carries no information:
   - file headers like `\brief Declares the public mpcabi API from runtime.hpp.`, `\brief Implements shared_heap.cpp.`,
     `\brief Declares the C ABI surface for c_api.h.`
   - definition comments in .cpp files like `/// \brief Implements SharedHeap::createNewAt.`
   - comments that restate the identifier: `/// Frame id.` above `FrameId frameId;`, `/// Moves a heap handle.` on a move
     constructor, `/// Returns the byte count.` on `value()`.
   Delete them. In a public header, replace a file header with one line saying what the header is for, or delete it.
2. Filler vocabulary used for emphasis: "intentionally", "deliberately", "explicitly" (unless it contrasts with an
   implicit form), "robust", "comprehensive", "seamless", "leverage", "crucial", "critical invariant", "it is worth
   noting", "note that", "this is intentional", "normative", "hardening", "audited", "publication gate", "scaffold",
   "disclaimer", "under the hood", "in other words".
3. Em dashes (U+2014) and en dashes used as punctuation. Use a comma, colon, parentheses or two sentences.
4. Hedging disclaimers and self-justification ("This is not a formal MISRA C++:2023 compliance claim...", "is not
   claimed to be a proven upstream TLSF implementation, a certified allocator..."). State what the thing is, once.
5. Aphorisms and slogans ("Lock-free does not mean lifetime-free.").
6. Meta sentences about the page itself ("This page shows...", "These pages only explain behavior that is difficult to
   infer from declarations.").
7. The same warning copied into several places. Keep it in the one page where a reader needs it and link to it.
8. Celebration banners in scripts ("ALL WINDOWS VALIDATION GATES PASSED"). Print a plain one-line result.

## Keep

- SPDX/license headers.
- Comments that explain why, state a precondition, ownership, units, thread-safety or failure behaviour.
- Doxygen on public API declarations when it adds information beyond the name (parameters with units or
  constraints, return value meaning, exceptions thrown, lifetime rules).
- `NOLINT` markers and their reason.

## Target voice

- Terse, factual, present tense, active voice. Guides address the reader as "you".
- Plain ASCII punctuation. Sentence-case headings.
- Code first, then the explanation of what it does.
- One idea per paragraph. Prefer a short table or list over a long paragraph of qualifications.
- Do not invent behaviour: every claim about the library must match the code.
