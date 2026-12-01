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

Three limits. First, the fan-out cap in `agents/orchestration-tiering.md` still holds: a three-agent frontier swarm does not run concurrently with a high-effort Sol lane. When the cap defers the swarm, the hub still decides, from the evidence in hand or with a smaller swarm, and records why. It does not ask the owner. Second, this rule never waives an approval gate the repo's own docs set (a golden re-bless, the closeout content review, anything that says a human must approve). The hub takes the documented approval or delegation path, and where that path truly needs the owner, it records that as one open item. It does not act around the gate. Third, a lane that cannot start agents (a read-only key, or any lane whose containment denies Agent/Task) does not run the swarm itself. It states the fork and its evidence in its verdict or receipt for the hub to adjudicate, and does not ask the owner. The acting hub is the exception: when it is itself a contained scheduled lane with no agent tools, it adjudicates from the receipts under its own tick procedure and acts, because no other hub exists to pass the decision to.

## 3. Merges and keys go to the hub, not to the owner

A side session never relays merges, keys or the merge queue through the owner. An interactive side session sends them to the hub session with SendMessage. A lane without a message tool (a review key, a producer) hands off through its verdict, receipt or summary file, which the launcher and hub collect; that is its route. A standalone session with no SendMessage route and no launcher states the missing route once in its final answer, with what it tried, and keeps the branch and evidence on disk for the hub. Include:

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

A GUI run started over SSH lands in Session 0, which uses the Intel iGPU, not the 4090. A Session 0 result is not evidence about the 4090. Do not change the owner's Windows graphics settings to get around it (NA-8). Run the GUI check in the console session through the tracked profiling runners, or use a headless CLI equivalent when the check does not need a window. If the console is locked and the check needs a window, that is physical presence: state it once, with the route you tried.
