#include "schema/table_schema.h"

#include "schema/index_schema.h"

#include "sql/lexer.h"
#include "sql/parser.h"

#include <algorithm>

namespace sqlio {
namespace schemadef {
namespace {

const Status kNotCreateTable(StatusCode::kError, "not a CREATE TABLE statement");
const Status kDuplicateColumn(StatusCode::kError, "duplicate column name");
const Status kTwoPrimaryKeys(StatusCode::kError, "table has more than one primary key");
const Status kAutoincrement(StatusCode::kError, "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
const Status kAutoincrementWithoutRowid(StatusCode::kError, "AUTOINCREMENT is not allowed on WITHOUT ROWID tables");
// sqlite3CreateForeignKey's refusals, in fixed texts.
const Status kForeignKeyOneColumn(StatusCode::kError, "a column's foreign key should reference only one column");
const Status kForeignKeyColumns(StatusCode::kError,
                                "number of columns in foreign key does not match the number of columns in the "
                                "referenced table");
const Status kForeignKeyUnknownColumn(StatusCode::kError, "unknown column in foreign key definition");

// sqlite3DbSpanDup: the text without the spaces at either end.
std::string trimmed(std::string_view text) {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  return std::string(text);
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

bool is_quote(char c) { return c == '"' || c == '\'' || c == '`' || c == '['; }

// sqlite3DequoteToken: the outer quotes off, if no other quote is inside.
std::string_view dequote_token(std::string_view t) {
  if (t.size() < 2 || !is_quote(t[0])) return t;
  for (std::size_t i = 1; i + 1 < t.size(); ++i) {
    if (is_quote(t[i])) return t;
  }
  return t.substr(1, t.size() - 2);
}

// sqlite3Dequote.
std::string dequote(std::string_view t) {
  if (t.empty() || !is_quote(t[0])) return std::string(t);
  const char quote = t[0] == '[' ? ']' : t[0];
  std::string out;
  for (std::size_t i = 1; i < t.size(); ++i) {
    if (t[i] == quote) {
      if (i + 1 < t.size() && t[i + 1] == quote) {
        out += quote;
        ++i;
      } else {
        break;
      }
    } else {
      out += t[i];
    }
  }
  return out;
}

struct ColumnType {
  std::string declared;
  sql::Affinity affinity = sql::Affinity::kBlob;  // BLOB only without a type
  bool integer = false;  // SQLite's COLTYPE_INTEGER: exactly the standard type INTEGER
};

// The declared type of a column from its type name as written
// (sqlite3AddColumn).
ColumnType column_type(std::string_view t) {
  // A type name that ends with "GENERATED ALWAYS" loses those two words.
  if (t.size() >= 16 && same_name(t.substr(t.size() - 6), "always")) {
    const std::string copy(t);
    const auto* z = reinterpret_cast<const unsigned char*>(copy.c_str());
    sql::Tk tk1 = sql::Tk::kIllegal;
    sql::Tk tk2 = sql::Tk::kIllegal;
    std::size_t e1 = 0;
    std::size_t e2 = 0;
    std::size_t e3 = 0;
    std::size_t at = 0;
    while (at < copy.size()) {
      sql::Tk tk = sql::Tk::kIllegal;
      const std::size_t n = sql::get_token(z + at, &tk);
      if (n == 0) break;
      at += n;
      if (tk == sql::Tk::kSpace || tk == sql::Tk::kComment) continue;
      tk2 = tk1;
      tk1 = tk;
      e3 = e2;
      e2 = e1;
      e1 = at;
    }
    if (tk1 == sql::Tk::kAlways && tk2 == sql::Tk::kGenerated) t = t.substr(0, e3);
  }
  ColumnType out;
  if (t.size() >= 3) {
    t = dequote_token(t);
    static const char* const kStandard[] = {"ANY", "BLOB", "INT", "INTEGER", "REAL", "TEXT"};
    for (const char* name : kStandard) {
      if (same_name(t, name)) {
        out.declared = name;
        out.affinity = sql::affinity_of_type(out.declared);
        out.integer = std::string_view(name) == "INTEGER";
        return out;
      }
    }
  }
  if (t.empty()) return out;  // no type: BLOB
  // A type, even one that dequotes to nothing (``), goes through
  // sqlite3AffinityType: "" is NUMERIC.
  out.declared = dequote(t);
  out.affinity = sql::affinity_of_type(out.declared);
  return out;
}

}  // namespace

bool is_virtual_table(std::string_view sql) {
  const std::string copy(sql);
  const auto* z = reinterpret_cast<const unsigned char*>(copy.c_str());
  std::size_t at = 0;
  int words = 0;
  while (at < copy.size() && words < 2) {
    sql::Tk tk = sql::Tk::kIllegal;
    const std::size_t n = sql::get_token(z + at, &tk);
    if (n == 0) break;
    if (tk != sql::Tk::kSpace && tk != sql::Tk::kComment) {
      if (++words == 2) return same_name(copy.substr(at, n), "virtual");
    }
    at += n;
  }
  return false;
}

bool same_name(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (lower(a[i]) != lower(b[i])) return false;
  }
  return true;
}

int TableSchema::find_column(std::string_view column) const {
  for (std::size_t i = 0; i < columns.size(); ++i) {
    if (same_name(columns[i].name, column)) return static_cast<int>(i);
  }
  return -1;
}

Result<TableSchema> table_schema(std::string_view sql) {
  sql::ParseLimits limits;
  const sql::ParseResult parsed = sql::parse_statement(sql, limits, sql::ParseMode::kSchema);
  if (!parsed.status.ok()) return parsed.status;
  if (!parsed.has_statement || parsed.statement.kind != sql::StatementKind::kCreateTable) return kNotCreateTable;
  const sql::Statement& st = parsed.statement;
  const sql::CreateTable& ct = st.create_table;

  TableSchema table;
  table.name = ct.table.name;
  table.without_rowid = ct.without_rowid;
  table.strict = ct.strict;
  std::vector<bool> integer_type;
  std::vector<bool> any_type;  // the standard type ANY
  for (const sql::ColumnDefinition& def : ct.columns) {
    if (table.find_column(def.name) >= 0) return kDuplicateColumn;
    ColumnSchema column;
    column.name = def.name;
    const ColumnType type = column_type(sql.substr(def.type.offset, def.type.length));
    column.declared_type = type.declared;
    column.affinity = type.affinity;
    if (def.has_collation) column.collation = def.collation;
    column.not_null = def.not_null;
    column.has_default = def.has_default;
    if (def.has_default) column.default_text = trimmed(sql.substr(def.default_text.offset, def.default_text.length));
    if (!def.checks.empty()) table.has_check = true;
    if (def.has_conflict_clause) table.has_conflict_clause = true;
    if (def.generated) {
      std::string kind = def.generated_kind;
      std::transform(kind.begin(), kind.end(), kind.begin(), upper);
      column.generated = kind == "STORED" ? Generated::kStored : Generated::kVirtual;
    }
    for (const sql::ForeignKeyClause& fk : def.foreign_keys) {
      if (fk.to.size() > 1) return kForeignKeyOneColumn;
      table.foreign_keys.push_back(ForeignKey{{def.name}, fk.table, fk.to, fk.on_delete, fk.on_update});
    }
    integer_type.push_back(type.integer);
    any_type.push_back(type.declared == "ANY");
    table.columns.push_back(std::move(column));

    // A PRIMARY KEY on this column (sqlite3AddPrimaryKey with no list): the
    // rowid if the type is INTEGER and the order is not DESC.
    if (def.primary_key) {
      // A second PRIMARY KEY, also on the same column (sqlite3AddPrimaryKey).
      if (table.has_primary_key ||
          std::count(def.keys.begin(), def.keys.end(), sql::ConstraintKind::kPrimaryKey) > 1) {
        return kTwoPrimaryKeys;
      }
      table.has_primary_key = true;
      const int index = static_cast<int>(table.columns.size()) - 1;
      table.columns.back().primary_key = true;
      if (type.integer && def.primary_key_order != sql::SortOrder::kDesc) {
        table.rowid_alias = index;
        table.autoincrement = def.autoincrement;
      } else if (def.autoincrement) {
        return kAutoincrement;
      }
    }
  }
  for (const sql::TableConstraint& c : ct.constraints) {
    if (c.kind == sql::ConstraintKind::kCheck) table.has_check = true;
    if (c.has_conflict_clause) table.has_conflict_clause = true;
    if (c.kind == sql::ConstraintKind::kForeignKey) {
      if (!c.foreign_key.to.empty() && c.foreign_key.to.size() != c.columns.size()) return kForeignKeyColumns;
      std::vector<std::string> from;  // as the table declares them (pTab->aCol[iFrom].zCnName)
      for (const std::string& name : c.columns) {
        const int column = table.find_column(name);
        if (column < 0) return kForeignKeyUnknownColumn;
        from.push_back(table.columns[static_cast<std::size_t>(column)].name);
      }
      table.foreign_keys.push_back(
          ForeignKey{std::move(from), c.foreign_key.table, c.foreign_key.to, c.foreign_key.on_delete,
                     c.foreign_key.on_update});
    }
    if (c.kind != sql::ConstraintKind::kPrimaryKey) continue;
    if (table.has_primary_key) return kTwoPrimaryKeys;
    table.has_primary_key = true;
    // The last term that names a column (under COLLATE; a string counts as
    // a name, sqlite3StringToId); the order of the term does not matter.
    int column = -1;
    for (const sql::OrderingTerm& term : c.terms) {
      sql::ExprId e = term.expr;
      while (st.exprs[static_cast<std::size_t>(e)].kind == sql::ExprKind::kCollate) {
        e = st.exprs[static_cast<std::size_t>(e)].left;
      }
      const sql::Expr& target = st.exprs[static_cast<std::size_t>(e)];
      if (target.kind == sql::ExprKind::kId || target.kind == sql::ExprKind::kString) {
        const int found = table.find_column(target.text);
        if (found >= 0) {
          column = found;
          table.columns[static_cast<std::size_t>(found)].primary_key = true;
        }
      }
    }
    if (c.terms.size() == 1 && column >= 0 && integer_type[static_cast<std::size_t>(column)]) {
      table.rowid_alias = column;
      table.autoincrement = c.autoincrement;
    } else if (c.autoincrement) {
      return kAutoincrement;
    }
  }
  // sqlite3EndTable.
  if (table.without_rowid) {
    if (table.autoincrement) return kAutoincrementWithoutRowid;
    table.rowid_alias = -1;  // the key becomes an index
    for (ColumnSchema& column : table.columns) {
      if (column.primary_key) column.not_null = true;
    }
  }
  if (table.strict) {
    for (std::size_t i = 0; i < table.columns.size(); ++i) {
      ColumnSchema& column = table.columns[i];
      if (any_type[i]) column.affinity = sql::Affinity::kBlob;
      if (column.primary_key && static_cast<int>(i) != table.rowid_alias) column.not_null = true;
    }
  }
  // The automatic indexes, in the order sqlite3CreateIndex is called.
  std::vector<IndexKey> keys;
  for (std::size_t i = 0; i < ct.columns.size(); ++i) {
    const sql::ColumnDefinition& def = ct.columns[i];
    for (const sql::ConstraintKind kind : def.keys) {
      IndexKey key;
      key.primary = kind == sql::ConstraintKind::kPrimaryKey;
      if (key.primary && static_cast<int>(i) == table.rowid_alias) continue;  // the rowid: no index
      KeyPart part;
      part.column = static_cast<int>(i);
      part.collation = table.columns[i].collation;  // the column's, as sqlite3AddCollateType leaves it
      part.descending = key.primary && def.primary_key_order == sql::SortOrder::kDesc;
      key.parts.push_back(part);
      keys.push_back(std::move(key));
    }
  }
  for (const sql::TableConstraint& c : ct.constraints) {
    if (c.kind != sql::ConstraintKind::kPrimaryKey && c.kind != sql::ConstraintKind::kUnique) continue;
    IndexKey key;
    key.primary = c.kind == sql::ConstraintKind::kPrimaryKey;
    bool resolved = true;
    for (const sql::OrderingTerm& term : c.terms) {
      const IndexTerm t = index_term(st, term, key.primary);
      const int column = t.is_name ? table.find_column(t.name) : -1;
      if (column < 0 || t.explicit_nulls) {
        resolved = false;  // SQLite refuses it ("expressions prohibited", "no such column", NULLS)
        if (table.keys_resolved) table.keys_unknown_column = t.is_name && column < 0 && !t.explicit_nulls;
        break;
      }
      KeyPart part;
      part.column = column;
      part.collation = t.collation.empty() ? table.columns[static_cast<std::size_t>(column)].collation : t.collation;
      part.descending = term.order == sql::SortOrder::kDesc;
      key.parts.push_back(part);
    }
    if (!resolved) {
      table.keys_resolved = false;
      continue;
    }
    if (key.primary && table.rowid_alias >= 0) continue;
    keys.push_back(std::move(key));
  }
  for (IndexKey& key : keys) {
    bool duplicate = false;
    for (IndexKey& earlier : table.automatic_indexes) {
      if (earlier.parts.size() != key.parts.size()) continue;
      bool same = true;
      for (std::size_t k = 0; same && k < key.parts.size(); ++k) {
        same = earlier.parts[k].column == key.parts[k].column &&
               same_name(earlier.parts[k].collation, key.parts[k].collation);
      }
      // A PRIMARY KEY like an earlier UNIQUE makes that index the primary
      // one (sqlite3CreateIndex: pIdx->idxType = SQLITE_IDXTYPE_PRIMARYKEY).
      if (same && key.primary) earlier.primary = true;
      duplicate = duplicate || same;
    }
    if (!duplicate) table.automatic_indexes.push_back(std::move(key));
  }
  // PRAGMA table_info's pk: 1 for the rowid's column; else the place in
  // the PRIMARY KEY's index (sqlite3PrimaryKeyIndex).
  if (table.rowid_alias >= 0) table.columns[static_cast<std::size_t>(table.rowid_alias)].pk_position = 1;
  for (const IndexKey& key : table.automatic_indexes) {
    if (!key.primary) continue;
    for (std::size_t k = 0; k < key.parts.size(); ++k) {
      ColumnSchema& c = table.columns[static_cast<std::size_t>(key.parts[k].column)];
      if (c.pk_position == 0) c.pk_position = static_cast<int>(k) + 1;
    }
  }
  return table;
}

}  // namespace schemadef
}  // namespace sqlio
