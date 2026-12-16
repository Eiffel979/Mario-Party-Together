#include "mpt/net/upnp.h"

#include <condition_variable>
#include <deque>
#include <functional>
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
  std::condition_variable wake;
  struct Job {
    bool is_add = false;  // skipped once stopping
    std::function<void(Shared&)> run;
  };
  std::deque<Job> jobs;
  std::vector<Done> done;
  bool stop = false;  // set by the destructor: run the queued removals, then exit
};

void UpnpPortMapper::runWorker(std::shared_ptr<Shared> s) {
  std::unique_lock lock(s->mutex);
  for (;;) {
    s->wake.wait(lock, [&] { return s->stop || !s->jobs.empty(); });
    if (s->jobs.empty()) return;  // stopping, nothing left
    auto job = std::move(s->jobs.front());
    s->jobs.pop_front();
    if (s->stop && job.is_add) continue;  // nobody will use it
    lock.unlock();
    job.run(*s);  // may block on the router
    lock.lock();
  }
}

UpnpPortMapper::UpnpPortMapper(std::shared_ptr<IUpnpBackend> backend) : shared_(std::make_shared<Shared>()) {
  shared_->backend = std::move(backend);
  std::thread(runWorker, shared_).detach();
}

UpnpPortMapper::~UpnpPortMapper() {
  stop();
  {
    std::lock_guard lock(shared_->mutex);
    shared_->stop = true;
  }
  shared_->wake.notify_all();
}

void UpnpPortMapper::submitAdd(std::uint64_t now_us) {
  const std::uint64_t attempt = ++attempt_;
  const std::uint16_t port = internal_port_;
  deadline_us_ = now_us + kTimeoutUs;
  std::lock_guard lock(shared_->mutex);
  shared_->jobs.push_back({true, [attempt, port](Shared& s) {
                             auto m = s.backend->add(port, kLeaseS);
                             std::unique_lock l(s.mutex);
                             if (s.stop) {  // the mapper is gone: undo at once
                               l.unlock();
                               if (m) s.backend->remove(*m);
                               return;
                             }
                             s.done.push_back({attempt, std::move(m)});
                           }});
  shared_->wake.notify_one();
}

void UpnpPortMapper::submitRemove(const IUpnpBackend::Mapping& m) {
  std::lock_guard lock(shared_->mutex);
  shared_->jobs.push_back({false, [m](Shared& s) { s.backend->remove(m); }});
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
  ++attempt_;  // an add still running no longer counts; poll removes what it made
  if (mapping_) {
    submitRemove(*mapping_);
    mapping_.reset();
    changed_ = true;
  }
  state_ = State::idle;
  renewing_ = false;
}

void UpnpPortMapper::poll(std::uint64_t now_us) {
  std::vector<Shared::Done> done;
  {
    std::lock_guard lock(shared_->mutex);
    done.swap(shared_->done);
  }
  for (auto& d : done) {
    if (d.attempt != attempt_) {
      // Too late (timed out or stopped): undo what the router did, unless it is the mapping we
      // hold (a renewal that answered late maps the same port).
      if (d.mapping && !(mapping_ && mapping_->external == d.mapping->external)) submitRemove(*d.mapping);
      continue;
    }
    if (d.mapping) {
      const bool same = mapping_ && mapping_->external == d.mapping->external;
      if (!same) changed_ = true;
      mapping_ = std::move(d.mapping);
      state_ = State::mapped;
      renew_at_us_ = mapping_->lease_s == 0 ? UINT64_MAX : now_us + std::uint64_t{mapping_->lease_s} * 500'000;
    } else {
      if (mapping_) changed_ = true;  // a renewal failed: the candidate is gone
      mapping_.reset();
      state_ = State::failed;
    }
    renewing_ = false;
  }

  if ((state_ == State::mapping || renewing_) && now_us >= deadline_us_) {
    ++attempt_;
    if (mapping_) {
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
