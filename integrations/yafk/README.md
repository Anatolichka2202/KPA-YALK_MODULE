# YAFK data processor — observation schema 1

Integration layer after liborbita. The library remains protocol-only. This
first slice observes already decoded words without modifying or dropping them.
The profile identifiers describe interpretation rules, not actual firmware IDs.

| Profile | Meaning |
| --- | --- |
| unverified | Default; numeric pattern matches can be recorded but no firmware semantics are assumed. |
| astra-init-observation-v1 | Candidate interpretation profile for a verified matching YAFK implementation; 0x2AA is ambiguous, not invalid. |

The installed firmware version is not established by this module. Confirm the
hardware/firmware revision and provenance before selecting the candidate profile.
Absence of the known pattern is not proof of data validity.

BRP engineering CSV diagnostics use the profile configured in
data/stand_brp.yaml, falling back to unverified. They add schema/profile and
observation counts in comment metadata; existing row layout and raw values are
unchanged. No acceptance criterion, freshness boundary, sample count or
measurement statistic is modified. Simulation uses unverified.

In DEV builds the M16 callback passes through a non-owning group view.
The interpretation profile is frozen at stream startup, and simulation uses
unverified. Raw words, group/cycle and source origin remain unchanged.
The passive analog observation panel and CSV metadata expose a numeric
sensitivity comparison (all observations vs. the subset outside the pattern).
This subset is not a validity classification or acceptance result. Empty
subsets have no min/max/mean. Discrete voltage and dry-contact points also
retain raw diagnostic samples, without changing capture length or verdicts.

Formal treatment of missing/ambiguous observations and confirmation of the
installed firmware are still tracked in #99. No automatic exclusion is used
for measurements or acceptance.
