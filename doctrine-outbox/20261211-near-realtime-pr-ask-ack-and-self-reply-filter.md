---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/near-realtime-pr-ask-ack-and-self-reply-filter
rule: Every PR-owning worker must watch both issue comments and inline review comments on its open PR, ignore self-replies by ACK/DISTINGUISH prefix or marker (never by GitHub login alone), dedupe retries by comment ID, wake on new reviewer asks even when idle, and ACK or DISTINGUISH every open blocker ask on the live PR head before the next push.
mechanism: Automated reviewer asks (Dot, Grok, Muse) often post under the repository owner login, so login-based self-filtering silently drops them; without a persistent watcher and pre-push check, asks lapse between pushes and LLM-timer polling wastes turns when no new ask exists.
check: Run a lightweight ETag-based watcher over issues/<pr>/comments and pulls/<pr>/comments that wakes the owning worker only when an unhandled non-ACK ask arrives, verify retry dedupe and self-reply filtering on an idle worker wake, and confirm zero unhandled asks before git push.
supersedes: none
evidence: measured
