#!/usr/bin/env bash
# Keep the fetch entry point for callers that fall back to running without a bundle.
echo 'test-impact-bundle: unavailable in this fork because the test-impact-artifact.yml workflow was removed' >&2
exit 1
