// Uniqueness of index entries (roadmap M6-5a; ADR-0011 "Uniqueness"):
// an entry's unique key is a range of keys (the same columns, any rowid);
// insert_unique fails at the statement when a live entry of the range is
// in the transaction's view or in the newest accepted state, and checks the
// range again at commit, where a live entry another transaction committed
// meanwhile is a lost insert race (CONSTRAINT), a tombstone is absent, and
// an insert taken back leaves a read of the key's absence (FR-TX-04).

#include "transaction/transaction_manager.h"

#include "storage/key_range.h"
#include "storage/versioned_table.h"

#include <gtest/gtest.h>

#include <string>

namespace sqlio {
namespace {

// Keys "<unique>/<rowid>": the range of unique key u is ["u/", "u0").
KeyRange unique_range(const std::string& u) { return KeyRange::between(u + "/", u + "0"); }
std::string key(const std::string& u, int rowid) { return u + "/" + std::to_string(rowid); }

void commit_insert(TransactionManager& manager, VersionedTable& index, const std::string& u, int rowid) {
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_unique(index, unique_range(u), key(u, rowid), "e").ok());
  ASSERT_TRUE(manager.commit(*txn).ok());
}

void commit_erase(TransactionManager& manager, VersionedTable& index, const std::string& u, int rowid) {
  auto txn = manager.begin();
  txn->erase(index, key(u, rowid));
  ASSERT_TRUE(manager.commit(*txn).ok());
}

TEST(UniqueIndexTest, AnOwnEntryOfTheUniqueKeyFailsTheStatement) {
  TransactionManager manager;
  VersionedTable index;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 1), "e").ok());
  EXPECT_EQ(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").code(), StatusCode::kConstraint);
  EXPECT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 1), "again").ok()) << "its own entry, rewritten";
  EXPECT_TRUE(txn->insert_unique(index, unique_range("b"), key("b", 2), "e").ok()) << "another unique key";
  txn->erase(index, key("a", 1));
  EXPECT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 3), "e").ok()) << "freed by our delete";
  ASSERT_TRUE(manager.commit(*txn).ok());
}

TEST(UniqueIndexTest, ACommittedEntryFailsTheStatementAndIsAReadValidatedAtCommit) {
  TransactionManager manager;
  VersionedTable index;
  VersionedTable other;
  commit_insert(manager, index, "a", 1);
  auto txn = manager.begin();
  EXPECT_EQ(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").code(), StatusCode::kConstraint);
  txn->put(other, "x", "acting on the key's existence");
  commit_erase(manager, index, "a", 1);  // the key it learned of goes away
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

TEST(UniqueIndexTest, AnEntryCommittedAfterTheSnapshotFailsTheStatementToo) {
  TransactionManager manager;
  VersionedTable index;
  auto txn = manager.begin();
  commit_insert(manager, index, "a", 1);
  EXPECT_EQ(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").code(), StatusCode::kConstraint);
  EXPECT_TRUE(txn->active());
  // Its own delete of an entry it never saw hides nothing.
  auto other = manager.begin();
  commit_insert(manager, index, "b", 1);
  other->erase(index, key("b", 1));
  EXPECT_EQ(other->insert_unique(index, unique_range("b"), key("b", 2), "e").code(), StatusCode::kConstraint);
}

TEST(UniqueIndexTest, AnEntryInTheSnapshotDeletedSinceStillFailsTheStatement) {
  TransactionManager manager;
  VersionedTable index;
  commit_insert(manager, index, "a", 1);
  auto txn = manager.begin();
  commit_erase(manager, index, "a", 1);
  EXPECT_EQ(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").code(), StatusCode::kConstraint)
      << "still in its view";
}

TEST(UniqueIndexTest, ADeletedInsertStillReadTheKeysAbsence) {
  TransactionManager manager;
  VersionedTable index;
  VersionedTable other;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  txn->erase(index, key("a", 2));
  txn->put(other, "x", "y");
  commit_insert(manager, index, "a", 1);
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

TEST(UniqueIndexTest, ALostRaceIsAConstraintAtCommit) {
  TransactionManager manager;
  VersionedTable index;
  auto winner = manager.begin();
  auto loser = manager.begin();
  ASSERT_TRUE(winner->insert_unique(index, unique_range("a"), key("a", 1), "e").ok());
  ASSERT_TRUE(loser->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  ASSERT_TRUE(manager.commit(*winner).ok());
  const Status lost = manager.commit(*loser);
  EXPECT_EQ(lost.code(), StatusCode::kConstraint) << lost.to_string();
  auto reader = manager.begin();
  EXPECT_FALSE(reader->get(index, key("a", 2)).value().found);
}

TEST(UniqueIndexTest, AKeyTakenAndFreedBeforeTheCommitIsFree) {
  TransactionManager manager;
  VersionedTable index;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  auto taker = manager.begin();
  ASSERT_TRUE(taker->insert_unique(index, unique_range("a"), key("a", 1), "e").ok());
  ASSERT_TRUE(manager.commit(*taker).ok());
  commit_erase(manager, index, "a", 1);
  EXPECT_TRUE(manager.commit(*txn).ok()) << "a tombstone counts as absent";
}

TEST(UniqueIndexTest, AWithdrawnInsertRetainsItsReadButCannotLoseAnInsertRace) {
  for (bool statement : {false, true}) {
    for (int rowid : {1, 2}) {  // another entry, or the exact key we withdrew
      TransactionManager manager;
      VersionedTable index;
      VersionedTable other;
      auto txn = manager.begin();
      const std::size_t mark = txn->savepoint();
      if (statement) txn->begin_statement();
      ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
      if (statement) {
        txn->rollback_statement();
      } else {
        txn->rollback_to(mark);
      }
      txn->put(other, "x", "y");
      commit_insert(manager, index, "a", rowid);
      EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
    }
  }
}

TEST(UniqueIndexTest, ReusingTheUniqueKeyAtAnotherRowidStillLosesAnInsertRace) {
  TransactionManager manager;
  VersionedTable index;
  auto txn = manager.begin();
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  txn->erase(index, key("a", 2));
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 3), "e").ok());
  commit_insert(manager, index, "a", 1);
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConstraint);
}

TEST(UniqueIndexTest, AWithdrawnKeyTakenAndFreedAgainIsStillAbsent) {
  TransactionManager manager;
  VersionedTable index;
  VersionedTable other;
  auto txn = manager.begin();
  const std::size_t mark = txn->savepoint();
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  txn->rollback_to(mark);
  txn->put(other, "x", "y");
  commit_insert(manager, index, "a", 1);
  commit_erase(manager, index, "a", 1);
  EXPECT_TRUE(manager.commit(*txn).ok());
}

TEST(UniqueIndexTest, RollingBackToAnUnchangedCommittedKeyDoesNotConflict) {
  TransactionManager manager;
  VersionedTable index;
  VersionedTable other;
  commit_insert(manager, index, "a", 1);
  auto txn = manager.begin();
  const std::size_t mark = txn->savepoint();
  txn->erase(index, key("a", 1));
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 2), "e").ok());
  txn->rollback_to(mark);
  txn->put(other, "x", "y");
  EXPECT_TRUE(manager.commit(*txn).ok());
}

TEST(UniqueIndexTest, ReinsertingACommittedEntryAfterDeletingItIsAReplacement) {
  TransactionManager manager;
  VersionedTable index;
  commit_insert(manager, index, "a", 1);
  auto txn = manager.begin();
  txn->erase(index, key("a", 1));
  ASSERT_TRUE(txn->insert_unique(index, unique_range("a"), key("a", 1), "e2").ok());
  // Someone else changes that entry: a conflict, not a lost insert race.
  auto writer = manager.begin();
  writer->put(index, key("a", 1), "e3");
  ASSERT_TRUE(manager.commit(*writer).ok());
  EXPECT_EQ(manager.commit(*txn).code(), StatusCode::kConflict);
}

}  // namespace
}  // namespace sqlio
