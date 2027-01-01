// The roadmap task named for each refusal of the compatibility check
// (roadmap M6-6b; api/file_check.h): matched on the fixed start of the
// engine's message, so an object's name cannot move a reason to another
// task, and one task for each of several reasons.

#include "api/file_check.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using sqlio::api::lifted_by;

TEST(FileCheckLiftedByTest, NamesInAReasonDoNotChangeItsTask) {
  EXPECT_EQ(lifted_by("partial index idx_STRICT"), "not planned yet (ADR-0011 leaves them out)");
  EXPECT_EQ(lifted_by("view WITHOUT ROWID table"), "M6.5 (views, triggers)");
  EXPECT_EQ(lifted_by("trigger collation in x"), "M6.5 (views, triggers)");
  EXPECT_EQ(lifted_by("STRICT table auto-vacuum"), "not planned yet (ADR-0013: by census)");
  EXPECT_EQ(lifted_by("collation in sqlite_stat1"), "not planned yet (only BINARY, NOCASE and RTRIM)");
  EXPECT_EQ(lifted_by("irregular sqlite_schema row view v"), "");
}

TEST(FileCheckLiftedByTest, EachKindOfReasonHasItsTask) {
  EXPECT_EQ(lifted_by("a table with indexes is read, not written, before M6-5"), "M6-5 (indexes)");
  EXPECT_EQ(lifted_by("a table with indexes is not dropped before M6-5"), "M6-5 (indexes)");
  EXPECT_EQ(lifted_by("CREATE VIRTUAL TABLE is not supported"), "not planned (virtual tables: ADR-0008)");
  EXPECT_EQ(lifted_by("virtual table vt"), "not planned (virtual tables: ADR-0008)");
  EXPECT_EQ(lifted_by("TEMP tables are not supported"), "not planned yet (ADR-0013: by census)");
  EXPECT_EQ(lifted_by("the sqlite_stat tables are not supported"), "not planned yet (ANALYZE)");
  EXPECT_EQ(lifted_by("file format write version above 2"), "not planned yet (file format, ADR-0007)");
  EXPECT_EQ(lifted_by(""), "");
}

TEST(FileCheckLiftedByTest, SeveralReasonsGiveEachTaskOnce) {
  using Reasons = std::vector<std::string>;
  EXPECT_EQ(lifted_by(Reasons{"UTF-16 text encoding", "auto-vacuum"}), "not planned yet (file format, ADR-0007)");
  EXPECT_EQ(lifted_by(Reasons{"writing a table with ON CONFLICT clauses is not supported",
                              "writing a table joined by a foreign key while foreign_keys is on is not supported "
                              "until M6-11"}),
            "M6-10 (ON CONFLICT); M6-11 (foreign keys)");
  EXPECT_EQ(lifted_by(Reasons{"a CHECK of the table is not supported",
                              "an INSERT leaving out a column whose DEFAULT is not supported"}),
            "M6.5-6 (built-in functions)");
  // Each reason alone: a name holding "; " adds no task.
  EXPECT_EQ(lifted_by(Reasons{"STRICT table a; auto-vacuum"}), "not planned yet (ADR-0013: by census)");
  EXPECT_EQ(lifted_by(Reasons{}), "");
}

}  // namespace
