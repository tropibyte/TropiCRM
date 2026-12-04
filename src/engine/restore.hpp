// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Tropibyte, Inc.

// Puts records back the way they were at an earlier moment, from a
// point-in-time copy of the org (storage::Database::restore_point_in_time).

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "engine/org.hpp"
#include "engine/record_service.hpp"
#include "storage/database.hpp"

namespace tcrm::engine {

struct RecordRestoreResult {
    size_t restored = 0;    // changed since, now back as they were
    size_t recreated = 0;   // gone from the live org (purged), put back
    size_t undeleted = 0;   // in the recycle bin now, live then
    size_t unchanged = 0;
    size_t deleted = 0;     // created since, and `delete_newer` was given
    std::vector<std::string> not_found;  // asked for, but in neither copy
};

/// Restores records of `object` in the live org from `past`: the ids
/// given, or every record of the object when `ids` is empty. Each record
/// gets back the field values it had (a new version, so caches and
/// optimistic locks see the change), roll-ups on its parents are
/// recalculated, and record events go out as for any save. Records created
/// since are left alone unless `delete_newer`, which moves them to the
/// recycle bin. One transaction. Throws ApiError.
RecordRestoreResult restore_records(RecordService& records, const std::shared_ptr<Org>& org,
                                    const storage::Database& past, const std::string& object,
                                    const std::vector<std::string>& ids, bool delete_newer);

}  // namespace tcrm::engine
