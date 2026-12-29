// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <set>
#include <string>
#include <vector>

#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"

namespace seabass::testing
{

// "Leave Out" on every row the test unticked itself, not on one that only went
// with another: for a test that needs the rest of its stick settled. Returns
// their keys.
inline std::set<std::string> leaveOutUnticked(gui::RekordboxExportSyncController &page)
{
    using Model = gui::RekordboxExportSyncListModel;
    using Row = Model::Row;
    const std::vector<Row> &rows = page.rows()->rows();
    std::set<std::string> listed;
    std::set<std::string> ticked;
    for (const Row &row : rows) {
        if (row.section == Model::Section::Conflicts || Model::writable(row.section)) {
            listed.insert(row.header.key);
        }
        for (const auto *conflict : Model::conflictsOf(row)) {
            listed.insert(conflict->header.key);
        }
        if (Model::writable(row.section) && row.included) {
            ticked.insert(row.header.key);
        }
    }
    const auto wentWithAnother = [&](const Row &row) {
        for (const auto &key : row.header.dependsOn) {
            if (listed.count(key) && !ticked.count(key)) {
                return true;
            }
        }
        return row.waits != Row::Waits::No || row.untickedByMark;
    };
    std::set<std::string> leftOut;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row &row = rows[i];
        if (Model::canKeepOut(row) && !row.included && !row.keptOut && (row.header.checkedByDefault || row.touched)
            && !wentWithAnother(row)) {
            leftOut.insert(row.header.key);
            page.setKeptOut(static_cast<int>(i), true);
        }
    }
    return leftOut;
}

// Those left out for this stage alone: a later tick or stage of the same page
// finds the rows as the test left them.
inline void stageLeavingOut(gui::RekordboxExportSyncController &page)
{
    const std::set<std::string> leftOut = leaveOutUnticked(page);
    page.stageSelected();
    const auto &rows = page.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].keptOut && leftOut.count(rows[i].header.key)) {
            page.setKeptOut(static_cast<int>(i), false);
        }
    }
}

}  // namespace seabass::testing
