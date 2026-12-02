# Development keys

The keys in this directory are public fixtures for local bring-up and tests.
For production, provision product-specific keys with
`python -m tools.chboot_tool keygen --out-dir <directory>` and configure
`[security]` to use them with `allow_dev_keys = false`. This setting defaults
to false and rejects the development paths and known key fingerprints.
Use `--development` to reproduce the public fixtures in a fresh directory.
