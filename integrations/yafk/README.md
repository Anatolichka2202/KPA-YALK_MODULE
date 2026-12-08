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

Further integration into a full versioned group-processing pipeline and
a separately agreed treatment of missing or ambiguous observations are tracked
in #99. No automatic exclusion is implemented.
