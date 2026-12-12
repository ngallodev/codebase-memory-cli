Thanks for opening this — it has been seen.

These steps help maintainers review your change.

- **Pass the Jenkins checks**, or say which failures you believe are pre-existing.
- **Keep the change to one claim** and reference the issue it fixes (`Fixes #N`). Bundled features and refactors get split before they get merged, which costs you a round trip.
- **Add a test that fails without your change.** If this fixes a bug, a reproduction we can run is worth more than a description of the symptom.
- **Keep it rebased** on `main` — the tree moves quickly, and a conflicting branch cannot be reviewed as the diff you intended.
- Every commit needs a sign-off (`git commit -s`) — CI enforces DCO.

Discuss changes to CLI operations, pipeline passes, the build system, or dependencies in the issue before implementation. See [What Requires Explicit Maintainer Approval](https://github.com/ngallodev/codebase-memory-cli/blob/main/CONTRIBUTING.md#what-requires-explicit-maintainer-approval).

**It will not be closed for inactivity.** No stale bot touches pull requests here.

Thanks for contributing!
