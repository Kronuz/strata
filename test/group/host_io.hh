// faultfs as a journal host's directory: the host takes its owner lock through lock_owner, which
// faultfs's io leaves to the base; this forwards everything else to it. `calls`, when given, counts
// the device flushes and ordering points made through it (the rule table's cells, by value).
#pragma once

#include "faultlab/faultfs.h"

#include <memory>

namespace fl = kronuz::faultlab;

namespace group_test {

namespace j = kronuz::journal;

struct device_calls {
	std::uint64_t flushes = 0, orders = 0;
	bool operator==(const device_calls&) const = default;
};

class host_io : public j::IO {
public:
	explicit host_io(fl::filesystem& fs, std::string directory = {}, device_calls* calls = nullptr) : io_(fs, std::move(directory)), calls_(calls) {}

	j::FilesystemClass directory_filesystem() const override { return io_.directory_filesystem(); }
	j::DirectoryTrust directory_trust() const override { return io_.directory_trust(); }
	std::unique_ptr<j::OwnerLock> acquire_owner(bool create) override { return io_.acquire_owner(create); }
	std::unique_ptr<j::OwnerLock> acquire_directory_owner() override { return io_.acquire_directory_owner(); }
	void open_existing_read_only_into(std::string_view n, j::File& f) override { io_.open_existing_read_only_into(n, f); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, j::File& f) override { return io_.open_reclaim_candidate_read_only_into(n, f); }
	std::unique_ptr<j::File> open_reclaim_candidate_read_only(std::string_view n) override { return io_.open_reclaim_candidate_read_only(n); }
	std::unique_ptr<j::File> open_existing(std::string_view n) override { return io_.open_existing(n); }
	std::unique_ptr<j::File> open_existing_read_only(std::string_view n) override { return io_.open_existing_read_only(n); }
	std::unique_ptr<j::File> create_exclusive(std::string_view n) override { return io_.create_exclusive(n); }
	void replace(std::string_view a, std::string_view b) override { io_.replace(a, b); }
	void remove(std::string_view n) override { io_.remove(n); }
	std::unique_ptr<j::DirectoryCursor> scan_directory() override { return io_.scan_directory(); }
	std::optional<j::EntryFootprint> entry_footprint(std::string_view n) override { return io_.entry_footprint(n); }
	void sync_directory() override { io_.sync_directory(); }
	void flush_device() override {
		if (calls_) { ++calls_->flushes; }
		io_.flush_device();
	}
	void order_files_and_directory(std::span<j::File* const> files) override {
		if (calls_) { ++calls_->orders; }
		io_.order_files_and_directory(files);
	}

protected:
	std::unique_ptr<j::OwnerLock> lock_owner(const j::OwnerLockOptions& o) override {
		switch (o.mode) {
		case j::OwnerLockMode::directory:
			return io_.acquire_directory_owner();
		case j::OwnerLockMode::file:
			return io_.acquire_owner(o.owner_file == j::OwnerFile::create_exclusive);
		case j::OwnerLockMode::both:
			break;
		}
		struct both final : j::OwnerLock {
			std::unique_ptr<j::OwnerLock> directory, file;
		};
		auto lock = std::make_unique<both>();
		lock->directory = io_.acquire_directory_owner();
		lock->file = io_.acquire_owner(o.owner_file == j::OwnerFile::create_exclusive);
		return lock;
	}

	fl::io io_;
	device_calls* calls_;
};

// faultfs as a group's directory: host_io's forwarding, and the calls a journal host leaves to
// the base forwarded too, so the group meets faultfs's io as it is.
class group_io final : public host_io {
public:
	using host_io::host_io;
	std::unique_ptr<j::File> open_reclaim_candidate(std::string_view n) override { return io_.open_reclaim_candidate(n); }
	void link(std::string_view a, std::string_view b) override { io_.link(a, b); }
	std::optional<j::EntryInspection> inspect_entry(std::string_view n) override { return io_.inspect_entry(n); }
};

}  // namespace group_test
