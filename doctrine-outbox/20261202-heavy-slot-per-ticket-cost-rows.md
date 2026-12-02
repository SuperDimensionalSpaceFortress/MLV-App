---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/heavy-slot-gate-records-no-per-ticket-cost
rule: ask to AdversarialLLM (owner of tools/heavy-slot; installed copy is commit fbc89018, installed by the owner after review under the 2026-10-19 option B): run each admitted child in a Windows Job object and write on the ticket's exit row cpu_s, wall_s, cores (cpu_s over wall_s), peak_commit_gb, I/O in MB (the spec splits it as io_read_mb and io_write_mb) and gpu (yes/no or device), plus a class label project:target:build|test|lint|link. The full field list is build-cost.v1 in bus branch spec/fleet-build-cost-sizing at efc6a065 (section 3). MLV-App adopts only after AdversarialLLM review and an owner install; its own label change is the separate card MLV-HEAVY-SLOT-LABELS-BY-TARGET-1.
mechanism: the gate admits by count and its ledger records wait and exit times, not what a build cost, so no instrument says what a slot is worth. On one mini 136 admits were labelled mlv:build and 134 mlv:pytest, all class=shared: about half of the heavy queue is test runs, and the sampler holds only host-level figures. Sizing slots by cost and fitting more projects per machine wait on measured per-ticket cost; the bounded second-slot A/B runs now on timing alone and becomes the first calibration point. Price: Job-object accounting adds a child wrapper to every admit; the fixed cap stays the default until about two weeks of rows exist.
applies: adversarialllm, mlv-app
check: no harness is pushed yet. The AdversarialLLM change is to carry a heavy-slot.test.mjs case that runs a child through the gate and asserts every named field and the label shape on its exit row; after the owner install, the newest exit rows in the gate ledger carry them, and a row without them falsifies the adoption.
supersedes: none
evidence: measured
