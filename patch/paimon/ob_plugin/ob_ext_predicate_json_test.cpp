// The test runner compiles this body after the production predicate parser
// definitions, without adding a test-only plugin ABI.

#include <cstdio>
#include <cstring>


class TestSchema : public paimon::Schema {
 public:
  paimon::Result<std::unique_ptr<ArrowSchema>> GetArrowSchema() const override {
    return paimon::Status::Invalid("unused");
  }
  paimon::Result<std::string> GetJsonSchema() const override {
    return std::string(R"schema({"fields":[{"name":"s","type":"STRING"},{"name":"v","type":"VARCHAR(10) NOT NULL"},{"name":"c","type":"CHAR(3)"},{"name":"cn","type":"CHAR(3) NOT NULL"},{"name":"cb","type":"CHAR(300)"},{"name":"id","type":"INT"},{"name":"d","type":"DATE"}]})schema");
  }
  std::vector<std::string> FieldNames() const override { return {"s", "id", "d", "v", "c", "cn", "cb"}; }
  paimon::Result<paimon::FieldType> GetFieldType(const std::string& name) const override {
    if (name == "s" || name == "v" || name == "c" || name == "cn" || name == "cb") {
      return paimon::FieldType::STRING;
    }
    if (name == "id") return paimon::FieldType::INT;
    if (name == "d") return paimon::FieldType::DATE;
    return paimon::Status::Invalid("unknown field");
  }
  std::optional<std::string> Comment() const override { return std::nullopt; }
};

class MissingLogicalSchema final : public TestSchema {
 public:
  paimon::Result<std::string> GetJsonSchema() const override {
    return paimon::Status::Invalid("logical schema unavailable");
  }
};

int main() {
  const auto schema = std::make_shared<TestSchema>();
  const std::vector<int32_t> fields;
  const char* compatible = R"({"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_0900_bin"},{"kind":"lit","value":"a"}]})";
  const char* incompatible = R"({"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]})";
  const char* missing = R"({"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s"},{"kind":"lit","value":"a"}]})";
  const char* numeric = R"({"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]})";
  // Test both optimizer (no projection) and reader (projected field IDs) paths.
  // Literal spaces must never be stripped, padded or enumerated for pushdown.
  for (const auto& projection : {fields, std::vector<int32_t>{42}}) {
    for (const std::string name : {"c", "cn", "cb", "v", "s"}) {
      const bool supported = name == "v" || name == "s";
      for (const std::string value : {"", "a", "a ", "a  ", "   "}) {
        for (const std::string op : {"eq", "ne", "lt", "le", "gt", "ge", "in", "not_in"}) {
          const std::string leaf = "{\"kind\":\"" +
              (op == "in" || op == "not_in" ? op : "cmp") +
              "\",\"op\":\"" + op + "\",\"children\":[{\"kind\":\"col\",\"col_idx\":42,\"name\":\"" +
              name + "\",\"collation\":\"utf8mb4_0900_bin\"},{\"kind\":\"lit\",\"value\":\"" + value + "\"}]}";
          for (bool full : {false, true}) {
            std::shared_ptr<paimon::Predicate> pred;
            if (parse_predicate_json(leaf.c_str(), schema, projection, pred, nullptr, full)
                != supported) return 11;
          }
          if (!supported) {
            std::vector<std::map<std::string, std::string>> partitions;
            if (parse_exact_partition_filter(leaf.c_str(), schema, partitions, nullptr)) return 12;
            for (const std::string compound : {"and", "or"}) {
              const std::string combined = "{\"kind\":\"" + compound + "\",\"children\":[" +
                  leaf + "," + numeric + "]}";
              std::shared_ptr<paimon::Predicate> pred;
              const bool partial = parse_predicate_json(combined.c_str(), schema, fields, pred, nullptr, false);
              if (partial != (compound == "and")) return 13;
              if (partial && pred->ToString() != "Equal(id, 1)") return 14;
              if (parse_predicate_json(combined.c_str(), schema, fields, pred, nullptr, true)) return 15;
              const std::string negated = "{\"kind\":\"not\",\"children\":[" + combined + "]}";
              if (parse_predicate_json(negated.c_str(), schema, fields, pred, nullptr, false)
                  != (compound == "or")) return 16;
              if (pred && compound == "or" && pred->ToString() != "NotEqual(id, 1)") return 17;
            }
          }
        }
      }
    }
  }
  for (const std::string kind : {"is_null", "is_not_null"}) {
    const std::string json = "{\"kind\":\"" + kind +
        "\",\"children\":[{\"kind\":\"col\",\"name\":\"c\"}]}";
    std::shared_ptr<paimon::Predicate> pred;
    if (!parse_predicate_json(json.c_str(), schema, fields, pred, nullptr, false)) return 18;
  }
  {
    const auto missing_schema = std::make_shared<MissingLogicalSchema>();
    std::shared_ptr<paimon::Predicate> pred;
    if (parse_predicate_json(compatible, missing_schema, fields, pred, nullptr, false)) return 19;
    if (!parse_predicate_json(numeric, missing_schema, fields, pred, nullptr, false)) return 20;
  }
  std::puts("CHAR comparisons, compound predicates, partition proofs and schema fallback passed");
  struct Case { const char* name; const char* json; bool full; bool expected; };
  const Case cases[] = {
      {"compatible string", compatible, true, true},
      {"incompatible string", incompatible, true, false},
      {"missing collation", missing, true, false},
      {"numeric", numeric, true, true},
      {"AND partial", R"({"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]})", false, true},
      {"AND full", R"({"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]})", true, false},
      {"NOT AND partial", R"({"kind":"not","children":[{"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]})", false, false},
      {"OR partial", R"({"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]})", false, false},
      {"NOT OR partial", R"({"kind":"not","children":[{"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]})", false, true},
      {"NOT OR full", R"({"kind":"not","children":[{"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]})", true, false},
      {"double NOT AND", R"({"kind":"not","children":[{"kind":"not","children":[{"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]}]})", false, true},
      {"NOT OR NOT", R"({"kind":"not","children":[{"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"not","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]}]})", false, true},
      {"NOT AND NOT", R"({"kind":"not","children":[{"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"not","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]}]})", false, false},
      {"NOT AND (NOT OR)", R"({"kind":"not","children":[{"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]},{"kind":"not","children":[{"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"2"}]}]}]}]}]})", false, false},
      {"NOT OR (NOT AND)", R"({"kind":"not","children":[{"kind":"or","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]},{"kind":"not","children":[{"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"s","collation":"utf8mb4_general_ci"},{"kind":"lit","value":"a"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"2"}]}]}]}]}]})", false, true},
      {"ABS node rejected", R"({"kind":"expr","op":"T_OP_EQ","op_id":101,"children":[{"kind":"expr","op":"T_OP_ABS","op_id":103,"children":[{"kind":"col","name":"id"}]},{"kind":"lit","value":"2"}]})", false, false},
      {"AND ABS partial", R"({"kind":"and","children":[{"kind":"expr","op":"T_OP_EQ","children":[{"kind":"expr","op":"T_OP_ABS","children":[{"kind":"col","name":"id"}]},{"kind":"lit","value":"2"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]})", false, true},
      {"NOT OR ABS partial", R"({"kind":"not","children":[{"kind":"or","children":[{"kind":"expr","op":"T_OP_EQ","children":[{"kind":"expr","op":"T_OP_ABS","children":[{"kind":"col","name":"id"}]},{"kind":"lit","value":"2"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]})", false, true},
      {"NOT AND ABS rejected", R"({"kind":"not","children":[{"kind":"and","children":[{"kind":"expr","op":"T_OP_EQ","children":[{"kind":"expr","op":"T_OP_ABS","children":[{"kind":"col","name":"id"}]},{"kind":"lit","value":"2"}]},{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]}]}]})", false, false},
  };
  for (const auto& tc : cases) {
    std::shared_ptr<paimon::Predicate> pred;
    const bool converted = parse_predicate_json(tc.json, schema, fields, pred, nullptr, tc.full)
                           && pred != nullptr;
    std::printf("%s: converted=%d expected=%d predicate=%s\n", tc.name, converted, tc.expected,
                pred ? pred->ToString().c_str() : "<none>");
    if (converted != tc.expected) return 1;
    if (std::strcmp(tc.name, "AND ABS partial") == 0 &&
        (!pred || pred->ToString() != "Equal(id, 1)")) return 2;
    if (std::strcmp(tc.name, "NOT OR ABS partial") == 0 &&
        (!pred || pred->ToString() != "NotEqual(id, 1)")) return 3;
  }

  struct PartitionCase { const char* name; const char* json; bool applied; };
  const PartitionCase partition_cases[] = {
      {"exact equality", numeric, true},
      {"unknown expression", R"({"kind":"expr","op":"T_OP_EQ","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]})", false},
      {"incompatible collation", incompatible, false},
      {"partial AND", R"({"kind":"and","children":[{"kind":"cmp","op":"eq","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]},{"kind":"expr","op":"T_OP_ABS","children":[{"kind":"col","name":"id"}]}]})", false},
      {"range is not exact partition map", R"({"kind":"cmp","op":"gt","children":[{"kind":"col","name":"id"},{"kind":"lit","value":"1"}]})", false},
      {"new range kind is not equality map", R"({"kind":"range_set","columns":[{"name":"id","ext_type":"INT","ranges":[{"lower":"1","lower_inclusive":true}]}]})", false},
  };
  for (const auto& tc : partition_cases) {
    std::vector<std::map<std::string, std::string>> partition_filters;
    const bool applied = parse_exact_partition_filter(tc.json, schema,
                                                       partition_filters, nullptr);
    std::printf("partition %s: applied=%d expected=%d\n", tc.name, applied, tc.applied);
    if (applied != tc.applied) return 5;
    if (applied && (partition_filters.size() != 1 ||
                    partition_filters[0].at("id") != "1")) return 6;
  }

  const char* date_range = R"({"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{"lower":"1994-01-01","lower_inclusive":true,"upper":"1995-01-01","upper_inclusive":false}]}]})";
  struct RangeCase { const char* name; const char* json; bool expected; };
  const RangeCase range_cases[] = {
      {"DATE range", date_range, true},
      {"INT range", R"({"kind":"range_set","columns":[{"name":"id","ext_type":"INT","ranges":[{"lower":"2","lower_inclusive":false,"upper":"7","upper_inclusive":true}]}]})", true},
      {"INT disjoint ranges", R"({"kind":"range_set","columns":[{"name":"id","ext_type":"INT","ranges":[{"lower":"-2","lower_inclusive":true,"upper":"0","upper_inclusive":false},{"lower":"7","lower_inclusive":true,"upper":"9","upper_inclusive":true}]}]})", true},
      {"multiple columns", R"({"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{"lower":"1994-01-01","lower_inclusive":true}]},{"name":"id","ext_type":"INT","ranges":[{"upper":"7","upper_inclusive":true}]}]})", true},
      {"unknown partition column", R"({"kind":"range_set","columns":[{"name":"id","ext_type":"INT","ranges":[{"lower":"2","lower_inclusive":true}]}]})", false},
      {"wrong type", R"({"kind":"range_set","columns":[{"name":"d","ext_type":"INT","ranges":[{"lower":"2","lower_inclusive":true}]}]})", false},
      {"string type", R"({"kind":"range_set","columns":[{"name":"s","ext_type":"STRING","ranges":[{"lower":"a","lower_inclusive":true}]}]})", false},
      {"invalid date", R"({"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{"lower":"not-a-date","lower_inclusive":true}]}]})", false},
      {"missing inclusive", R"({"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{"lower":"1994-01-01"}]}]})", false},
      {"whole range", R"({"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{}]}]})", false},
      {"NOT range rejected", R"({"kind":"not","children":[{"kind":"range_set","columns":[{"name":"d","ext_type":"DATE","ranges":[{"lower":"1994-01-01","lower_inclusive":true}]}]}]})", false},
      {"old predicate", R"({"kind":"cmp","op":"ge","children":[{"kind":"col","name":"d"},{"kind":"lit","value":"1994-01-01"}]})", false},
  };
  for (const auto& tc : range_cases) {
    std::shared_ptr<paimon::Predicate> pred;
    const std::vector<std::string> keys =
        (std::strcmp(tc.name, "INT range") == 0 ||
         std::strcmp(tc.name, "INT disjoint ranges") == 0)
            ? std::vector<std::string>{"id"}
        : std::strcmp(tc.name, "multiple columns") == 0
            ? std::vector<std::string>{"d", "id"}
            : std::vector<std::string>{"d"};
    const bool applied = parse_exact_partition_range_set(
        tc.json, schema, keys, pred);
    std::printf("range partition %s: applied=%d expected=%d predicate=%s\n",
                tc.name, applied, tc.expected,
                pred ? pred->ToString().c_str() : "<none>");
    if (applied != tc.expected || (applied && pred == nullptr)) return 7;
    if (std::strcmp(tc.name, "INT disjoint ranges") == 0 &&
        pred->ToString() !=
            "Or([And([GreaterOrEqual(id, -2), LessThan(id, 0)]), "
            "And([GreaterOrEqual(id, 7), LessOrEqual(id, 9)])])") return 8;
  }
  std::shared_ptr<paimon::Predicate> date_predicate;
  if (!parse_exact_partition_range_set(date_range, schema, {"d"},
                                       date_predicate)) return 9;
  if (date_predicate->ToString()
      != "And([GreaterOrEqual(d, 8766), LessThan(d, 9131)])") return 10;
  return 0;
}
