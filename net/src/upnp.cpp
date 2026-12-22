#include "mpt/net/upnp.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace mpt::net {

struct UpnpPortMapper::Shared {
  struct Done {
    std::uint64_t attempt = 0;
    std::optional<IUpnpBackend::Mapping> mapping;
  };
  std::shared_ptr<IUpnpBackend> backend;
  std::mutex mutex;
  std::condition_variable wake;  // the worker: a job, or stop
  std::condition_variable idle;  // flush(): the queue ran dry
  struct Job {
    std::uint64_t attempt = 0;  // an add's attempt; 0 for a removal
    std::uint16_t port = 0;     // an add's internal port
    std::optional<IUpnpBackend::Mapping> remove;
  };
  std::deque<Job> jobs;
  std::vector<Done> done;     // results of the current attempt only
  std::uint64_t current = 0;  // the attempt whose answer counts, as the mapper's attempt_
  bool busy = false;          // the worker is in a router call
  bool stop = false;          // set by the destructor: run the queued removals, then exit
};

// Every router call is serial on this thread, so a cancelled add is undone here, before the next
// job runs: its removal can never land after a newer add that got the same external port.
void UpnpPortMapper::runWorker(std::shared_ptr<Shared> s) {
  std::unique_lock lock(s->mutex);
  for (;;) {
    s->wake.wait(lock, [&] { return s->stop || !s->jobs.empty(); });
    if (s->jobs.empty()) return;  // stopping, nothing left
    auto job = std::move(s->jobs.front());
    s->jobs.pop_front();
    if (!job.remove && (s->stop || job.attempt != s->current)) {  // cancelled before it ran
      if (s->jobs.empty()) s->idle.notify_all();
      continue;
    }
    s->busy = true;
    lock.unlock();
    if (job.remove) {
      s->backend->remove(*job.remove);
      lock.lock();
    } else {
      auto m = s->backend->add(job.port, kLeaseS);  // may block on the router
      lock.lock();
      if (s->stop || job.attempt != s->current) {
        // Cancelled (stopped, timed out or the mapper is gone) while the router answered.
        if (m) {
          lock.unlock();
          s->backend->remove(*m);
          lock.lock();
        }
      } else {
        s->done.push_back({job.attempt, std::move(m)});
      }
    }
    s->busy = false;
    if (s->jobs.empty()) s->idle.notify_all();
  }
}

UpnpPortMapper::UpnpPortMapper(std::shared_ptr<IUpnpBackend> backend) : shared_(std::make_shared<Shared>()) {
  shared_->backend = std::move(backend);
  std::thread(runWorker, shared_).detach();
}

UpnpPortMapper::~UpnpPortMapper() {
  {
    std::lock_guard lock(shared_->mutex);
    // Under the lock that sets stop, so nothing the worker finishes is missed: an add it is
    // still in is undone by the worker (it sees stop), one already in `done` is removed here.
    cancelLocked();
    if (mapping_) shared_->jobs.push_back({0, 0, *mapping_});
    shared_->stop = true;
  }
  shared_->wake.notify_all();
}

void UpnpPortMapper::cancelLocked() {
  shared_->current = ++attempt_;
  // Finished adds that poll has not collected: undone in order, ahead of any later add.
  for (auto& d : shared_->done) {
    if (d.mapping) shared_->jobs.push_back({0, 0, std::move(d.mapping)});
  }
  shared_->done.clear();
}

void UpnpPortMapper::submitAdd(std::uint64_t now_us) {
  deadline_us_ = now_us + kTimeoutUs;
  {
    std::lock_guard lock(shared_->mutex);
    cancelLocked();  // nothing older counts any more
    shared_->jobs.push_back({attempt_, internal_port_, std::nullopt});
  }
  shared_->wake.notify_one();
}

void UpnpPortMapper::submitRemove(const IUpnpBackend::Mapping& m) {
  {
    std::lock_guard lock(shared_->mutex);
    shared_->jobs.push_back({0, 0, m});
  }
  shared_->wake.notify_one();
}

void UpnpPortMapper::cancel() {
  {
    std::lock_guard lock(shared_->mutex);
    cancelLocked();
  }
  shared_->wake.notify_one();
}

void UpnpPortMapper::start(std::uint16_t internal_port, std::uint64_t now_us) {
  if (state_ == State::mapping || state_ == State::mapped) return;
  internal_port_ = internal_port;
  state_ = State::mapping;
  renewing_ = false;
  submitAdd(now_us);
}

void UpnpPortMapper::stop() {
  cancel();  // an add still running no longer counts: the worker undoes it
  if (mapping_) {
    submitRemove(*mapping_);
    mapping_.reset();
    changed_ = true;
  }
  state_ = State::idle;
  renewing_ = false;
}

bool UpnpPortMapper::flush(std::chrono::milliseconds limit) {
  limit = std::min(limit, kMaxFlush);
  std::unique_lock lock(shared_->mutex);
  return shared_->idle.wait_for(lock, limit, [&] { return shared_->jobs.empty() && !shared_->busy; });
}

void UpnpPortMapper::poll(std::uint64_t now_us) {
  std::vector<Shared::Done> done;
  {
    std::lock_guard lock(shared_->mutex);
    done.swap(shared_->done);
  }
  for (auto& d : done) {
    if (d.attempt != attempt_) continue;  // cannot happen: cancelLocked takes stale results
    if (d.mapping) {
      // Any change of the external address (a new public IP, the same port) changes the
      // candidate. The old mapping is removed only when the PORT differs: a router deletes by
      // port and protocol, so removing a same-port mapping would close the one just renewed.
      // Not by gateway handle either: one router can answer under two control URLs (after a
      // restart, say), and removing through the old one would close the live port. A same-port
      // mapping left on a different router ends with its lease.
      if (!(mapping_ && mapping_->external == d.mapping->external)) changed_ = true;
      if (mapping_ && mapping_->external.port != d.mapping->external.port) submitRemove(*mapping_);
      mapping_ = std::move(d.mapping);
      state_ = State::mapped;
      renew_at_us_ = mapping_->lease_s == 0 ? UINT64_MAX : now_us + std::uint64_t{mapping_->lease_s} * 500'000;
    } else {
      if (mapping_) {
        // A renewal failed: the candidate is gone. The old mapping may stay open until its
        // lease ends, so it is removed (best effort: the router may have forgotten UPnP).
        submitRemove(*mapping_);
        changed_ = true;
      }
      mapping_.reset();
      state_ = State::failed;
    }
    renewing_ = false;
  }

  if ((state_ == State::mapping || renewing_) && now_us >= deadline_us_) {
    cancel();  // the add still running is undone by the worker when it returns
    if (mapping_) {
      // A renewal timed out: the old mapping may still be open on the router. Removed after the
      // late renewal is undone, both on the worker.
      submitRemove(*mapping_);
      changed_ = true;
      mapping_.reset();
    }
    state_ = State::failed;
    renewing_ = false;
  }
  if (state_ == State::mapped && !renewing_ && now_us >= renew_at_us_) {
    renewing_ = true;
    submitAdd(now_us);
  }
}

std::optional<Candidate> UpnpPortMapper::candidate() const {
  if (state_ != State::mapped || !mapping_) return std::nullopt;
  return Candidate{CandidateKind::upnp, mapping_->external};
}

bool UpnpPortMapper::takeChanged() { return std::exchange(changed_, false); }

}  // namespace mpt::net
