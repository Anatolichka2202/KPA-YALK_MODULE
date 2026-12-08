# YAFK data processor — observation schema 1

Integration layer after liborbita. The library remains protocol-only. This
first slice observes already decoded words without modifying or dropping them.
The profile identifiers describe interpretation rules, not actual firmware IDs.

| Profile | Meaning |
| --- | --- |
| unverified | Default; numeric pattern matches can be recorded but no firmware semantics are assumed. |
| astra-init-observation-v1 | Observation-only candidate profile; no exclusion. |
| astra-init-adaptive-dev-v1 | Explicit experimental acquisition hypothesis: a matching word indicates missing source data. DEV physical scenario points only. |

The installed firmware version is not established by this module. Confirm the
hardware/firmware revision and provenance before selecting the candidate profile.
Absence of the known pattern is not proof of data validity.

BRP engineering CSV diagnostics use the profile configured in
data/stand_brp.yaml, falling back to unverified. The configured DEV profile
is provisional and must not be treated as firmware identification. Simulation
uses unverified. Formal builds do not activate adaptive acquisition.

In DEV builds the M16 callback passes through a non-owning group view.
The interpretation profile is frozen at stream startup, and simulation uses
unverified. Raw words, group/cycle and source origin remain unchanged.
The passive analog observation panel and CSV metadata expose a numeric
sensitivity comparison (all observations vs. the subset outside the pattern).
This subset is not a validity classification or acceptance result. Empty
subsets have no min/max/mean. Discrete voltage and dry-contact points also
retain raw diagnostic samples, without changing capture length or verdicts.

Adaptive DEV acquisition (issue #99): retain the existing required sample
count and absolute capture deadline; no value band, loss-percentage cutoff or
extra time allowance. Only the explicit experimental profile activates this
path. Discrete samples are accumulated individually; analog samples retain
the original non-overlapping 16-sample window boundaries, and incomplete
windows are not evaluated. The next full window can replace a lost one.
Every observed word and its disposition is retained, with longest consecutive
missing run and recovery counts. Failure to reach the target before the
deadline is incomplete acquisition, not a metrological mismatch. Presence
checks, RS-485, group ordering/freshness and hardware cleanup remain unchanged.
Physical firmware confirmation and methodological acceptance are still pending.
