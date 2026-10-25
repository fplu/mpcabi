## What and why

## Tests

## Checklist

- [ ] CI passes, or I ran the legs of my systems
  ([build and test](https://github.com/fplu/mpcabi/blob/main/CONTRIBUTING.md#build-and-test)).
- [ ] A test covers the change and fails without it.
- [ ] Synchronization change: the review checklist of `docs/internals/synchronization.md` is answered above.
- [ ] Wire or heap layout change: `ProtocolVersion` or `HeapLayoutVersion` raised, Compatibility line added.
- [ ] Public API change: header comments, pages, a CHANGELOG line and, for a break, migration notes.
- [ ] `uv run scripts/check_docs.py` passes.
