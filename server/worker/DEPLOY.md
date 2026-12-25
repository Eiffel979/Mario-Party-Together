# Deploying the room-listing service

`.github/workflows/deploy-room-service.yml` deploys this Worker when a push to `main` changes it, or
when you start it by hand. Every deployment waits for your approval. Until step 4 below is done, the job is skipped and nothing
happens.

Nobody else needs your Cloudflare token or account ID: not a contributor, not an AI agent. Paste them
only into the GitHub secret form of step 3. Never put them in a chat, an issue, a commit, a file in
this folder or a terminal that someone else can read.

## Set up, once

**1. Cloudflare: the workers.dev name.** In the Cloudflare dashboard open *Workers & Pages*. If it asks for
a `workers.dev` subdomain, choose one. It becomes part of the public address
(`mpt-rooms.<subdomain>.workers.dev`), so do not use your name. Stay on the Free plan.

**2. GitHub: the environment.** In the repository open *Settings > Environments > New environment* and
name it `room-service`.
- Turn on *Required reviewers* and add yourself. Leave *Prevent self-review* off: with it on you could not
  approve deployments that your own merges start.
- Turn off *Allow administrators to bypass configured protection rules*.
- Under *Deployment branches and tags* choose *Selected branches and tags* and add `main` only.

**3. The token.** Have the environment page from step 2 open in one tab, so that the token goes straight
from one form to the other.
- In Cloudflare create an API token with *Create Custom Token*. Give it one permission: *Account*, *Workers
  Scripts*, *Edit*. Under *Account Resources* include only the account to deploy to. Add no zone
  permission. An end date is a good idea; put the renewal in your calendar.
- On the GitHub environment page, under *Environment secrets*, add `CLOUDFLARE_API_TOKEN` with the
  token, and `CLOUDFLARE_ACCOUNT_ID` with the account ID, which *Workers & Pages* shows. Use
  **environment** secrets, not repository secrets: other workflows can read repository secrets.
- Close the Cloudflare page. It shows the token only once and you do not need a copy.

**4. Switch it on.** Under *Settings > Secrets and variables > Actions > Variables* add the repository
variable `ROOM_SERVICE_DEPLOY` with the value `true`. Do this last. The environment has to exist first,
because GitHub creates a missing one without any protection.

**5. First deployment.** Under *Actions* open *Deploy room service*, choose *Run workflow* and leave the
branch at `main`. The tests run first; then approve the deployment when it asks for a review. Later merges
that change the Worker start it by themselves.

Only one run goes on at a time, so a run that waits for your approval should hold back a newer one (GitHub's
documented behaviour; not tried here yet). If you do not want the waiting run, reject it, and the newer
one starts. If none is left, choose *Run workflow* again.

If a token ever shows up anywhere, delete it in Cloudflare and repeat step 3. To stop deployments,
delete the variable. To take the service down, delete the Worker in Cloudflare; hosted games keep
running without it.

## After the first deployment

Add the repository variable `ROOM_SERVICE_URL` with the public address
(`https://mpt-rooms.<subdomain>.workers.dev`). Later deployments then end with the part of the conformance
suite that runs against a live server. To run it by hand, see [../README.md](../README.md).

Nothing before the first deployment can show the following. Check each and write the result into ADR 0015
section 5.5:

| Question | How to check |
|---|---|
| Is the Durable Object created on a Free account, with SQLite storage? | The first deployment succeeds, and the round trip in the conformance suite passes. |
| Does a 25 s wait (`setTimeout`) count as CPU time? | Keep an events request open for 25 s. Then look at the CPU time of the Worker in *Metrics*. Cloudflare's page names only network waits. |
| Does a full list stay within the CPU limit? | *Metrics*, CPU time at the 99th percentile. On a development PC a list of 50 out of 1000 rooms took 1.4 ms (median) in Node. |
| How many requests and how much duration does one party use? | *Metrics* of the Worker and of the Durable Object after one evening. The estimate is below. |
| Does the Worker see the player's real IPv4 or IPv6 address? | Publish a room from the app and join it from another network. |
| What happens over a daily limit? | Cloudflare documents that further operations fail until 00:00 UTC. The app must then still offer a direct address. |

**Estimate.** A generous party (10 minutes in the lobby, 90 minutes of play, some browsing) uses about 270
Worker requests, 430 Durable Object requests (57 of them alarms) and 240 written rows. The limit of 100,000
Durable Object requests a day then allows about 230 parties a day.

**Known limits.**
- One caller can use up the free daily quota: 100,000 Durable Object requests a day are about 1.2 a second,
  and refused requests count too. The service then fails until 00:00 UTC. Hosted games keep running.
- Limits count IPv6 by /64. Whoever holds a /56 or a /48 gets more than one share of every limit.
- Expired rooms, with the players' addresses, are deleted at most 60 s late by an alarm. If the daily limit
  also stops the alarm, they stay stored until the object runs again after 00:00 UTC. They are not given out.

**No separate IPv4 and IPv6 host names.** Cloudflare lets only Enterprise zones turn IPv6 off, and only for a
whole zone. So there are no `v4.` and `v6.` names. The app resolves the one name itself and picks the
address family for each request.

**Logs.** `wrangler.toml` turns off logs, traces and wrangler's metrics, and the Worker logs nothing itself.
Do not turn on *Workers Logs* or *Logpush* in the dashboard: they would keep the players' addresses.
