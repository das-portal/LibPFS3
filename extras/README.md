# Existing independent checker

pfs3check-0.15.0 is the unchanged checker source recovered from the prior audit
archive. It is separate from the new libPFS3 0.15.0-rc2 release, despite the similar
version numbers. Its original licence, design notes and provenance are retained.
The safety suite builds it and invokes it after every recovered image outcome.
This is a separate code-path checker, not an official AmigaOS validation service.
