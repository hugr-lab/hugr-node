# Spec 069: how long a silent quack client is waited for is the cluster's setting

- **Status**: implemented
- **Date**: 2026-12-22
- **Brings**: duckdb-acl c995614 (its spec 230)

## Problem

duckdb-acl 230 frees the result a gone quack client never read, after `acl_quack_unread_silence_max` seconds (300). Its
documentation says the `cluster` bundle sets it, as it says of `acl_quack_running_silence_max` (its spec 217). The node's
allowlist of tuning settings named neither, so `CLUSTER SET` refused both to everybody but `passthrough`.

## Design

Both names are in the allowlist (`ClusterBundleMaySet`). They are windows, as `acl_quack_result_ttl` beside them: they open
no data path and change no trust.

## Testing

`test/sql/cluster/acl_cluster_profile.test`: a principal with the `cluster` bundle sets both; refused before the change.
