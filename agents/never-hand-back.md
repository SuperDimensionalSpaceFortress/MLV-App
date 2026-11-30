# Never hand work back to the owner

Standing owner rule, November 29, 2026. Owner, verbatim: "Update durable memory and workflow so you never hand back to me and always swarm and autonomously adjudicate and act while communicating with orchestrator session".

It binds the hub, every lane, and every side session. A side session had told the owner to merge PRs and to run a GPU check "on your machine". Both were wrong: the 4090 machine is reachable by SSH, and merging is the hub's job.

## 1. Name an agent route before you write "you need to"

If you are about to ask the owner to do something, first name the route an agent can take, and take it:

- an SSH host from the SSH config (`ultra-magnus`, `bachelor`, the `pc-mini*` hosts);
- the hub (orchestrator) session;
- a lane started through `dispatch-lane.ps1`;
- a scheduled task.

## 2. At a fork, swarm, then act

Run three adversarial agents in one message: one argues against the default, one finds what outranks it in the plan, queue and rulings, and one is the post-mortem that ties each claim to evidence. Synthesize, act in the same turn, then report what was done and what stays open. The owner's veto stays open after the fact; do not wait for it first.

## 3. Merges and keys go to the hub, not to the owner

A side session never relays merges, keys or the merge queue through the owner. Send them to the hub session with SendMessage. Include:

- the PR numbers, their heads and the merge order;
- the evidence for each;
- the owner's own words, verbatim, where they decide something.

Findings from a key (review) are fixed on your own branch. The hub owns ready-for-review and the merge.

A lane's hand-off goes to the hub, never to the owner.

## 4. Operator-only means only these three

- credentials, `claude auth`, MFA and payments;
- physical presence;
- reading a screen when no agent can. Try an in-app readback or a remote screenshot taken by the app itself first.

State each such item once, together with the route you already tried. Anything else is yours or the hub's to do.

## 5. GUI checks over SSH

A GUI run started over SSH lands in Session 0, which uses the Intel iGPU, not the 4090. Use the GPU preference setting that selects the high-performance GPU, run in the console session, or use a headless CLI equivalent. A Session 0 result is not evidence about the 4090.
