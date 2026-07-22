//
// Copyright 2019 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#include "googlesql/local_service/local_service_analysis.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "google/protobuf/descriptor.pb.h"
#include "googlesql/common/errors.h"
#include "googlesql/common/proto_helper.h"
#include "googlesql/local_service/local_service.pb.h"
#include "googlesql/local_service/state.h"
#include "googlesql/parser/parse_tree_serializer.h"
#include "googlesql/parser/parser.h"
#include "googlesql/proto/simple_catalog.pb.h"
#include "googlesql/public/analyzer.h"
#include "googlesql/public/analyzer_output.h"
#include "googlesql/public/builtin_function.h"
#include "googlesql/public/builtin_function_options.h"
#include "googlesql/public/constant_evaluator.h"
#include "googlesql/public/formatter_options.h"
#include "googlesql/public/function.h"
#include "googlesql/public/id_string.h"
#include "googlesql/public/language_options.h"
#include "googlesql/public/lenient_formatter.h"
#include "googlesql/public/property_graph.h"
#include "googlesql/public/simple_catalog.h"
#include "googlesql/public/simple_catalog_util.h"
#include "googlesql/public/simple_table.pb.h"
#include "googlesql/public/sql_formatter.h"
#include "googlesql/public/table_from_proto.h"
#include "googlesql/public/table_valued_function.h"
#include "googlesql/public/type.h"
#include "googlesql/public/type.pb.h"
#include "googlesql/public/value.h"
#include "googlesql/public/value.pb.h"
#include "googlesql/resolved_ast/resolved_ast.h"
#include "googlesql/resolved_ast/resolved_node.h"
#include "googlesql/resolved_ast/sql_builder.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/bind_front.h"
#include "googlesql/base/check.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "googlesql/base/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/optional.h"
#include "googlesql/base/map_util.h"
#include "googlesql/base/ret_check.h"
#include "googlesql/base/status_builder.h"

namespace googlesql {
namespace local_service {

namespace {

absl::Status ResolvePropertyDefinitionsForSimpleCatalog(
    const AnalyzerOptions& options, SimpleCatalog& catalog,
    std::vector<std::unique_ptr<const AnalyzerOutput>>& artifacts) {
  absl::flat_hash_set<const PropertyGraph*> graphs;
  GOOGLESQL_RETURN_IF_ERROR(catalog.GetPropertyGraphs(&graphs));
  for (const PropertyGraph* graph : graphs) {
    GOOGLESQL_RETURN_IF_ERROR(ResolveGraphPropertyDefinitions(options.language(), graph,
                                                    &catalog, artifacts));
  }
  return absl::OkStatus();
}

}  // namespace

void PopulateExistingPoolsToFileDescriptorSetMap(
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    FileDescriptorSetMap* file_descriptor_set_map) {
  file_descriptor_set_map->clear();

  for (int i = 0; i < pools.size(); ++i) {
    std::unique_ptr<Type::FileDescriptorEntry>& entry =
        (*file_descriptor_set_map)[pools[i]];
    ABSL_CHECK_EQ(entry.get(), nullptr);
    entry = std::make_unique<Type::FileDescriptorEntry>();
    entry->descriptor_set_index = i;
  }

  ABSL_CHECK_EQ(pools.size(), file_descriptor_set_map->size());
}

absl::StatusOr<std::unique_ptr<RegisteredDescriptorPoolState>>
RegisteredDescriptorPoolState::Create(
    const google::protobuf::FileDescriptorSet& fdset) {
  auto pool = std::make_unique<google::protobuf::DescriptorPool>();
  GOOGLESQL_RETURN_IF_ERROR(AddFileDescriptorSetToPool(&fdset, pool.get()));

  return absl::WrapUnique(new RegisteredDescriptorPoolState(std::move(pool)));
}

const google::protobuf::DescriptorPool* RegisteredDescriptorPoolState::pool() {
  if (is_builtin_) {
    return google::protobuf::DescriptorPool::generated_pool();
  } else {
    return pool_.get();
  }
}

RegisteredDescriptorPoolPool::RegisteredDescriptorPoolPool() {
  int64_t id = Register(new RegisteredDescriptorPoolState(
      RegisteredDescriptorPoolState::builtin_descriptor_pool_t()));
  ABSL_CHECK_NE(id, -1);
  builtin_pool_ = Get(id);
}

absl::StatusOr<std::unique_ptr<RegisteredCatalogState>>
RegisteredCatalogState::Create(
    const SimpleCatalogProto& proto,
    const google::protobuf::Map<std::string, TableContent>& tables_contents,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    absl::flat_hash_set<int64_t> owned_descriptor_pool_ids) {
  std::unique_ptr<SimpleCatalog> catalog;

  if (tables_contents.empty()) {
    // If there are is no table content to be set then there is no need
    // to serialize the Tables independently and we can deserialize
    // the Catalog proto as it is
    GOOGLESQL_RETURN_IF_ERROR(SimpleCatalog::Deserialize(proto, pools, &catalog));
  } else {
    // Make a copy of the original immutable Catalog proto, which will be
    // mutable and will allow us to manipulate the tables' contents
    SimpleCatalogProto proto_copy = proto;
    proto_copy.clear_table();

    // Deserialize the Catalog proto with the tables
    GOOGLESQL_RETURN_IF_ERROR(SimpleCatalog::Deserialize(proto_copy, pools, &catalog));

    // Deserialize each individual Table proto, set its content if provided
    // and then add the Table to the Catalog
    const TypeDeserializer type_deserializer =
        TypeDeserializer(catalog->type_factory(), pools);
    for (const SimpleTableProto& table_proto : proto.table()) {
      const std::string& name = table_proto.has_name_in_catalog()
                                    ? table_proto.name_in_catalog()
                                    : table_proto.name();
      GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<SimpleTable> table,
                       DeserializeTable(name, table_proto, tables_contents,
                                        type_deserializer));

      if (!catalog->AddOwnedTableIfNotPresent(name, std::move(table))) {
        return ::googlesql_base::InvalidArgumentErrorBuilder()
               << "Duplicate table '" << name << "' in serialized catalog";
      }
    }
  }

  return absl::WrapUnique(new RegisteredCatalogState(
      std::move(catalog), std::move(owned_descriptor_pool_ids)));
}

absl::StatusOr<std::unique_ptr<SimpleTable>>
RegisteredCatalogState::DeserializeTable(
    absl::string_view name, const SimpleTableProto& proto,
    const google::protobuf::Map<std::string, TableContent>& tables_contents,
    const TypeDeserializer& type_deserializer) {
  GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<SimpleTable> table,
                   SimpleTable::Deserialize(proto, type_deserializer));

  const TableContent* table_content = googlesql_base::FindOrNull(tables_contents, name);
  if (table_content == nullptr || !table_content->has_table_data()) {
    return table;
  }

  const TableData& table_data = table_content->table_data();

  std::vector<std::vector<Value>> content;
  for (const auto& row : table_data.row()) {
    std::vector<Value> googlesql_row;
    for (int i = 0; i < row.cell_size(); i++) {
      GOOGLESQL_ASSIGN_OR_RETURN(
          auto googlesql_value,
          Value::Deserialize(row.cell(i), table->GetColumn(i)->GetType()));
      googlesql_row.push_back(googlesql_value);
    }
    content.push_back(std::move(googlesql_row));
  }
  table->SetContents(std::move(content));

  return table;
}

GoogleSqlLocalServiceAnalysisImpl::GoogleSqlLocalServiceAnalysisImpl()
    : registered_descriptor_pools_(new RegisteredDescriptorPoolPool()),
      registered_catalogs_(new RegisteredCatalogPool()) {}

GoogleSqlLocalServiceAnalysisImpl::~GoogleSqlLocalServiceAnalysisImpl() =
    default;

void GoogleSqlLocalServiceAnalysisImpl::CleanupCatalog(
    std::optional<int64_t>* catalog_id) {
  if (catalog_id->has_value()) {
    registered_catalogs_->Delete(**catalog_id);
  }
}

void GoogleSqlLocalServiceAnalysisImpl::CleanupDescriptorPools(
    absl::flat_hash_set<int64_t>* descriptor_pool_ids) {
  for (int64_t pool_id : *descriptor_pool_ids) {
    registered_descriptor_pools_->Delete(pool_id);
  }
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::RegisterNewDescriptorPools(
    std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>&
        descriptor_pool_states,
    absl::flat_hash_set<int64_t>& registered_descriptor_pool_ids,
    DescriptorPoolIdList& descriptor_pool_id_list) {
  registered_descriptor_pool_ids.clear();
  descriptor_pool_id_list.Clear();
  for (std::shared_ptr<RegisteredDescriptorPoolState>& pool_state :
       descriptor_pool_states) {
    if (!pool_state->IsRegistered()) {
      // Not registered, so we registered it, and own it.
      int64_t pool_id = registered_descriptor_pools_->Register(pool_state);
      GOOGLESQL_RET_CHECK_NE(-1, pool_id)
          << "Failed to register descriptor pool, this shouldn't happen";
      registered_descriptor_pool_ids.insert(pool_id);
    }
    descriptor_pool_id_list.add_registered_ids(pool_state->GetId());
  }
  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<const ConstantEvaluator>>
GoogleSqlLocalServiceAnalysisImpl::MaybeCreateConstantEvaluator(
    const AnalyzerOptionsProto& options_proto, AnalyzerOptions* options) {
  if (options_proto.use_constant_evaluator()) {
    return ::googlesql_base::UnimplementedErrorBuilder()
           << "use_constant_evaluator requires the evaluator-backed local "
              "service (//googlesql/local_service:local_service)";
  }
  return nullptr;
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::GetTableFromProto(
    const TableFromProtoRequest& request, SimpleTableProto* response) {
  TypeFactory factory;
  google::protobuf::DescriptorPool pool;
  GOOGLESQL_RETURN_IF_ERROR(
      AddFileDescriptorSetToPool(&request.file_descriptor_set(), &pool));
  const google::protobuf::Descriptor* proto_descr =
      pool.FindMessageTypeByName(request.proto().proto_name());
  if (proto_descr == nullptr) {
    return ::googlesql_base::UnknownErrorBuilder()
           << "Proto type name not found: " << request.proto().proto_name();
  }
  if (proto_descr->file()->name() != request.proto().proto_file_name()) {
    return ::googlesql_base::UnknownErrorBuilder()
           << "Proto " << request.proto().proto_name() << " found in "
           << proto_descr->file()->name() << ", not "
           << request.proto().proto_file_name() << " as specified.";
  }
  TableFromProto table(proto_descr->name());
  GOOGLESQL_RETURN_IF_ERROR(table.Init(proto_descr, &factory));
  FileDescriptorSetMap file_descriptor_set_map;
  GOOGLESQL_RETURN_IF_ERROR(table.Serialize(&file_descriptor_set_map, response));
  if (!file_descriptor_set_map.empty()) {
    GOOGLESQL_RET_CHECK_EQ(1, file_descriptor_set_map.size())
        << "Table from proto " << proto_descr->full_name()
        << " uses unknown DescriptorPool, this shouldn't happen.";
    GOOGLESQL_RET_CHECK_EQ(0, file_descriptor_set_map.at(&pool)->descriptor_set_index)
        << "Table from proto " << proto_descr->full_name()
        << " uses unknown DescriptorPool, this shouldn't happen.";
  }
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::GetDescriptorPools(
    const DescriptorPoolListProto& descriptor_pool_list,
    std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>&
        descriptor_pool_states,
    std::vector<const google::protobuf::DescriptorPool*>& descriptor_pools) {
  using Definition = DescriptorPoolListProto::Definition;
  descriptor_pool_states.clear();
  descriptor_pools.clear();
  for (const Definition& definition : descriptor_pool_list.definitions()) {
    std::shared_ptr<RegisteredDescriptorPoolState> state;
    switch (definition.definition_case()) {
      case Definition::kFileDescriptorSet: {
        GOOGLESQL_ASSIGN_OR_RETURN(state, RegisteredDescriptorPoolState::Create(
                                    definition.file_descriptor_set()));
        break;
      }
      case Definition::kRegisteredId: {
        state = registered_descriptor_pools_->Get(definition.registered_id());
        if (state == nullptr) {
          return absl::Status(
              absl::StatusCode::kInvalidArgument,
              absl::StrCat("Invalid DescriptorPoolList::Definition: unknown "
                           "registered_id",
                           definition));
        }
        break;
      }
      case Definition::kBuiltin: {
        state = registered_descriptor_pools_->GetBuiltinDescriptorPoolState();
        break;
      }
      default:
        return absl::Status(
            absl::StatusCode::kInvalidArgument,
            absl::StrCat(
                "Invalid DescriptorPoolList::Definition contains unknown "
                "definition type",
                definition));
    }
    descriptor_pool_states.push_back(state);
    GOOGLESQL_RET_CHECK_NE(state->pool(), nullptr);
    descriptor_pools.push_back(state->pool());
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::Analyze(
    const AnalyzeRequest& request, AnalyzeResponse* response) {
  std::shared_ptr<RegisteredCatalogState> catalog_state;
  std::vector<const google::protobuf::DescriptorPool*> pools;
  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;

  GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                     descriptor_pool_states, pools));
  GOOGLESQL_RETURN_IF_ERROR(GetCatalogState(request, {}, pools, catalog_state));
  if (request.has_sql_expression()) {
    return AnalyzeExpressionImpl(request, pools, catalog_state->GetCatalog(),
                                 response);
  } else {
    return AnalyzeImpl(request, pools, catalog_state->GetCatalog(), response);
  }
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::AnalyzeImpl(
    const AnalyzeRequest& request,
    const std::vector<const google::protobuf::DescriptorPool*>& pools, Catalog* catalog,
    AnalyzeResponse* response) {
  GOOGLESQL_RET_CHECK(catalog->Is<SimpleCatalog>());
  GOOGLESQL_RET_CHECK_NE(catalog, nullptr);

  AnalyzerOptions options;
  TypeFactory factory;
  GOOGLESQL_RETURN_IF_ERROR(AnalyzerOptions::Deserialize(request.options(), pools,
                                               &factory, &options));
  std::vector<std::unique_ptr<const AnalyzerOutput>> property_graph_artifacts;
  GOOGLESQL_RETURN_IF_ERROR(ResolvePropertyDefinitionsForSimpleCatalog(
      options, *catalog->GetAs<SimpleCatalog>(), property_graph_artifacts));
  GOOGLESQL_ASSIGN_OR_RETURN(
      std::unique_ptr<const ConstantEvaluator> constant_evaluator,
      MaybeCreateConstantEvaluator(request.options(), &options));

  if (!(request.has_sql_statement() || request.has_parse_resume_location())) {
    return ::googlesql_base::UnknownErrorBuilder()
           << "Unrecognized AnalyzeRequest target " << request.target_case();
  }
  std::unique_ptr<const AnalyzerOutput> output;

  if (request.has_sql_statement()) {
    absl::string_view sql = request.sql_statement();

    GOOGLESQL_RETURN_IF_ERROR(
        googlesql::AnalyzeStatement(sql, options, catalog, &factory, &output));

    GOOGLESQL_RETURN_IF_ERROR(
        SerializeResolvedOutput(output.get(), pools, sql, response));
  } else if (request.has_parse_resume_location()) {
    bool at_end_of_input;
    ParseResumeLocation location =
        ParseResumeLocation::FromProto(request.parse_resume_location());
    GOOGLESQL_RETURN_IF_ERROR(googlesql::AnalyzeNextStatement(
        &location, options, catalog, &factory, &output, &at_end_of_input));

    GOOGLESQL_RETURN_IF_ERROR(SerializeResolvedOutput(output.get(), pools,
                                            location.input(), response));
    response->set_resume_byte_position(location.byte_position());
  }
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::AnalyzeExpressionImpl(
    const AnalyzeRequest& request,
    const std::vector<const google::protobuf::DescriptorPool*>& pools, Catalog* catalog,
    AnalyzeResponse* response) {
  GOOGLESQL_RET_CHECK(catalog->Is<SimpleCatalog>());
  GOOGLESQL_RET_CHECK_NE(catalog, nullptr);

  AnalyzerOptions options;
  TypeFactory factory;
  GOOGLESQL_RETURN_IF_ERROR(AnalyzerOptions::Deserialize(request.options(), pools,
                                               &factory, &options));
  std::vector<std::unique_ptr<const AnalyzerOutput>> property_graph_artifacts;
  GOOGLESQL_RETURN_IF_ERROR(ResolvePropertyDefinitionsForSimpleCatalog(
      options, *catalog->GetAs<SimpleCatalog>(), property_graph_artifacts));
  GOOGLESQL_ASSIGN_OR_RETURN(
      std::unique_ptr<const ConstantEvaluator> constant_evaluator,
      MaybeCreateConstantEvaluator(request.options(), &options));

  if (request.has_sql_expression()) {
    std::unique_ptr<const AnalyzerOutput> output;
    TypeFactory factory;

    absl::string_view sql = request.sql_expression();

    GOOGLESQL_RETURN_IF_ERROR(
        googlesql::AnalyzeExpression(sql, options, catalog, &factory, &output));

    GOOGLESQL_RETURN_IF_ERROR(
        SerializeResolvedOutput(output.get(), pools, sql, response));
  }
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::BuildSql(
    const BuildSqlRequest& request, BuildSqlResponse* response) {
  std::shared_ptr<RegisteredCatalogState> catalog_state;
  std::vector<const google::protobuf::DescriptorPool*> pools;

  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;

  GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                     descriptor_pool_states, pools));
  GOOGLESQL_RETURN_IF_ERROR(GetCatalogState(request, {}, pools, catalog_state));
  IdStringPool string_pool;
  ResolvedNode::RestoreParams restore_params(
      pools, catalog_state->GetCatalog(),
      catalog_state->GetCatalog()->type_factory(), &string_pool);

  std::unique_ptr<ResolvedNode> ast;
  if (request.has_resolved_statement()) {
    GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<ResolvedStatement> statement,
                     ResolvedStatement::RestoreFrom(
                         request.resolved_statement(), restore_params));
    ast = std::move(statement);
  } else if (request.has_resolved_expression()) {
    GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<ResolvedExpr> expression,
                     ResolvedExpr::RestoreFrom(request.resolved_expression(),
                                               restore_params));
    ast = std::move(expression);
  } else {
    return absl::OkStatus();
  }

  googlesql::SQLBuilder::SQLBuilderOptions builder_options;
  builder_options.catalog = catalog_state->GetCatalog();
  googlesql::SQLBuilder sql_builder(builder_options);

  GOOGLESQL_CHECK_OK(ast->Accept(&sql_builder));
  response->set_sql(sql_builder.sql());
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::ExtractTableNamesFromStatement(
    const ExtractTableNamesFromStatementRequest& request,
    ExtractTableNamesFromStatementResponse* response) {
  LanguageOptions language_options = request.has_options()
                                         ? LanguageOptions(request.options())
                                         : LanguageOptions();

  googlesql::TableNamesSet table_names;
  if (request.allow_script()) {
    GOOGLESQL_RETURN_IF_ERROR(googlesql::ExtractTableNamesFromScript(
        request.sql_statement(), googlesql::AnalyzerOptions(language_options),
        &table_names));
  } else {
    GOOGLESQL_RETURN_IF_ERROR(googlesql::ExtractTableNamesFromStatement(
        request.sql_statement(), googlesql::AnalyzerOptions(language_options),
        &table_names));
  }
  for (const std::vector<std::string>& table_name : table_names) {
    ExtractTableNamesFromStatementResponse_TableName* table_name_field =
        response->add_table_name();
    for (const std::string& name_segment : table_name) {
      table_name_field->add_table_name_segment(name_segment);
    }
  }
  return absl::OkStatus();
}

absl::Status
GoogleSqlLocalServiceAnalysisImpl::ExtractTableNamesFromNextStatement(
    const ExtractTableNamesFromNextStatementRequest& request,
    ExtractTableNamesFromNextStatementResponse* response) {
  ParseResumeLocation location =
      ParseResumeLocation::FromProto(request.parse_resume_location());

  LanguageOptions language_options = request.has_options()
                                         ? LanguageOptions(request.options())
                                         : LanguageOptions();

  bool at_end_of_input;
  googlesql::TableNamesSet table_names;
  GOOGLESQL_RETURN_IF_ERROR(googlesql::ExtractTableNamesFromNextStatement(
      &location, googlesql::AnalyzerOptions(language_options), &table_names,
      &at_end_of_input));

  for (const std::vector<std::string>& table_name : table_names) {
    ExtractTableNamesFromNextStatementResponse_TableName* table_name_field =
        response->add_table_name();
    for (const std::string& name_segment : table_name) {
      table_name_field->add_table_name_segment(name_segment);
    }
  }

  response->set_resume_byte_position(location.byte_position());

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::SerializeResolvedOutput(
    const AnalyzerOutput* output,
    const std::vector<const google::protobuf::DescriptorPool*>& pools,
    absl::string_view statement, AnalyzeResponse* response) {
  FileDescriptorSetMap file_descriptor_set_map;
  PopulateExistingPoolsToFileDescriptorSetMap(pools, &file_descriptor_set_map);

  if (output->resolved_statement() != nullptr) {
    GOOGLESQL_RETURN_IF_ERROR(output->resolved_statement()->SaveTo(
        &file_descriptor_set_map, response->mutable_resolved_statement()));
  } else {
    GOOGLESQL_RETURN_IF_ERROR(output->resolved_expr()->SaveTo(
        &file_descriptor_set_map, response->mutable_resolved_expression()));
  }

  // If the file_descriptor_set_map contains more descriptor pools than those
  // passed in the request, the additional one must be the generated descriptor
  // pool. The reason is that some built-in functions use the DatetimePart
  // enum whose descriptor comes from the generated pool.
  // TODO: Describe the descriptor pool passing contract in detail
  // with a doc, and put a link here.
  if (file_descriptor_set_map.size() != pools.size()) {
    GOOGLESQL_RET_CHECK_EQ(file_descriptor_set_map.size(), pools.size() + 1)
        << "Analyzer result of " << statement
        << " uses unknown DescriptorPool, this shouldn't happen.";
    const auto& entry =
        file_descriptor_set_map.at(google::protobuf::DescriptorPool::generated_pool());
    GOOGLESQL_RET_CHECK_NE(entry.get(), nullptr)
        << "Analyzer result of " << statement
        << " uses unknown DescriptorPool, this shouldn't happen.";
    GOOGLESQL_RET_CHECK_EQ(entry->descriptor_set_index, pools.size())
        << "Analyzer result of " << statement
        << " uses unknown DescriptorPool, this shouldn't happen.";
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::FormatSql(
    const FormatSqlRequest& request, FormatSqlResponse* response) {
  return ::googlesql::FormatSql(request.sql(), response->mutable_sql());
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::LenientFormatSql(
    const FormatSqlRequest& request, FormatSqlResponse* response) {
  ::googlesql::FormatterOptions options(request.options());
  std::vector<FormatterRange> ranges(request.byte_ranges_size());
  std::transform(request.byte_ranges().begin(), request.byte_ranges().end(),
                 ranges.begin(), [](FormatterRangeProto f) {
                   return FormatterRange({.start = f.start(), .end = f.end()});
                 });
  absl::StatusOr<std::string> result =
      ::googlesql::LenientFormatSqlByteRanges(request.sql(), ranges, options);
  if (result.ok()) {
    response->set_sql(result.value());
  }
  return result.status();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::RegisterCatalog(
    const RegisterCatalogRequest& request, RegisterResponse* response) {
  std::vector<std::shared_ptr<RegisteredDescriptorPoolState>>
      descriptor_pool_states;
  std::vector<const google::protobuf::DescriptorPool*> pools;

  GOOGLESQL_RETURN_IF_ERROR(GetDescriptorPools(request.descriptor_pool_list(),
                                     descriptor_pool_states, pools));

  absl::flat_hash_set<int64_t> owned_descriptor_pool_ids;
  // On error, make sure we don't leak any registered descriptor pools.
  auto descriptor_pool_cleanup = absl::MakeCleanup(absl::bind_front(
      &GoogleSqlLocalServiceAnalysisImpl::CleanupDescriptorPools, this,
      &owned_descriptor_pool_ids));
  for (std::shared_ptr<RegisteredDescriptorPoolState>& pool_state :
       descriptor_pool_states) {
    if (!pool_state->IsRegistered()) {
      // Not registered, so we registered it, and own it.
      int64_t pool_id = registered_descriptor_pools_->Register(pool_state);
      GOOGLESQL_RET_CHECK_NE(-1, pool_id)
          << "Failed to register descriptor pool, this shouldn't happen";
      owned_descriptor_pool_ids.insert(pool_id);
    }
    response->mutable_descriptor_pool_id_list()->add_registered_ids(
        pool_state->GetId());
  }

  GOOGLESQL_ASSIGN_OR_RETURN(std::unique_ptr<RegisteredCatalogState> state,
                   RegisteredCatalogState::Create(
                       request.simple_catalog(), request.table_content(), pools,
                       owned_descriptor_pool_ids));
  int64_t id = registered_catalogs_->Register(std::move(state));
  GOOGLESQL_RET_CHECK_NE(-1, id) << "Failed to register catalog, this shouldn't happen.";

  response->set_registered_id(id);
  // No errors, caller is now responsible for the prepared expression and
  // therefore any owned descriptor pools.
  std::move(descriptor_pool_cleanup).Cancel();

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::UnregisterCatalog(int64_t id) {
  std::shared_ptr<RegisteredCatalogState> state = registered_catalogs_->Get(id);
  if (state == nullptr) {
    return MakeSqlError() << "Unknown catalog ID: " << id;
  }

  absl::Status status;
  for (int64_t pool_id : state->owned_descriptor_pool_ids()) {
    if (!registered_descriptor_pools_->Delete(pool_id)) {
      status = MakeSqlError() << "Unknown descriptor pool ID: " << pool_id;
    }
  }
  if (!registered_catalogs_->Delete(id)) {
    status = MakeSqlError() << "Failed to fully delete catalog ID: " << id;
  }
  return status;
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::GetBuiltinFunctions(
    const GoogleSQLBuiltinFunctionOptionsProto& proto,
    GetBuiltinFunctionsResponse* resp) {
  TypeFactory factory;
  absl::flat_hash_map<std::string, std::unique_ptr<Function>> functions;
  absl::flat_hash_map<std::string, std::unique_ptr<TableValuedFunction>>
      table_valued_functions;
  BuiltinFunctionOptions options(proto);
  absl::flat_hash_map<std::string, const Type*> types;

  GOOGLESQL_RETURN_IF_ERROR(GetBuiltinFunctionsAndTypes(options, factory, functions,
                                              types, table_valued_functions));

  FileDescriptorSetMap file_descriptor_set_map;
  for (const auto& function : functions) {
    GOOGLESQL_RETURN_IF_ERROR(function.second->Serialize(&file_descriptor_set_map,
                                               resp->add_function()));
  }

  for (const auto& table_valued_function : table_valued_functions) {
    GOOGLESQL_RETURN_IF_ERROR(table_valued_function.second->Serialize(
        &file_descriptor_set_map, resp->add_table_valued_function()));
  }

  auto& response_types = *resp->mutable_types();
  for (const auto& [name, type] : types) {
    TypeProto& type_proto = response_types[name];
    GOOGLESQL_RETURN_IF_ERROR(type->SerializeToProtoAndDistinctFileDescriptors(
        &type_proto, &file_descriptor_set_map));
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::GetLanguageOptions(
    const LanguageOptionsRequest& request, LanguageOptionsProto* response) {
  googlesql::LanguageOptions options;
  if (request.has_maximum_features() && request.maximum_features()) {
    options.EnableMaximumLanguageFeatures();
  }
  if (request.has_language_version()) {
    options.SetLanguageVersion(request.language_version());
  }
  options.Serialize(response);
  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::GetAnalyzerOptions(
    const AnalyzerOptionsRequest& request, AnalyzerOptionsProto* response) {
  googlesql::AnalyzerOptions options;
  FileDescriptorSetMap unused_map;
  return options.Serialize(&unused_map, response);
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::Parse(
    const ParseRequest& request, ParseResponse* response) {
  auto language_options =
      request.has_options()
          ? std::make_unique<LanguageOptions>(request.options())
          : std::make_unique<LanguageOptions>();

  ParserOptions parser_options = ParserOptions(
      /*id_string_pool=*/nullptr, /*arena=*/nullptr,
      language_options ? *language_options : LanguageOptions());

  if (request.allow_script()) {
    return ParseScriptImpl(request, response, parser_options);
  } else {
    return ParseStatementImpl(request, response, parser_options);
  }
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::ParseStatementImpl(
    const ParseRequest& request, ParseResponse* response,
    ParserOptions& parser_options) {
  std::unique_ptr<ParserOutput> parser_output;

  if (request.has_sql_statement()) {
    absl::string_view sql = request.sql_statement();

    GOOGLESQL_RETURN_IF_ERROR(ParseStatement(sql, parser_options, &parser_output));

    return ParseTreeSerializer::Serialize(parser_output->statement(),
                                          response->mutable_parsed_statement());
  } else if (request.has_parse_resume_location()) {
    bool at_end_of_input;
    ParseResumeLocation location =
        ParseResumeLocation::FromProto(request.parse_resume_location());
    GOOGLESQL_RETURN_IF_ERROR(ParseNextStatement(&location, parser_options,
                                       &parser_output, &at_end_of_input));

    response->set_resume_byte_position(location.byte_position());
    return ParseTreeSerializer::Serialize(parser_output->statement(),
                                          response->mutable_parsed_statement());
  } else {
    return ::googlesql_base::UnknownErrorBuilder() << "ParseRequest target not set";
  }

  return absl::OkStatus();
}

absl::Status GoogleSqlLocalServiceAnalysisImpl::ParseScriptImpl(
    const ParseRequest& request, ParseResponse* response,
    ParserOptions& parser_options) {
  std::unique_ptr<ParserOutput> parser_output;

  if (request.has_sql_statement()) {
    absl::string_view sql = request.sql_statement();

    GOOGLESQL_RETURN_IF_ERROR(
        ParseScript(sql, parser_options,
                    {.mode = ErrorMessageMode::ERROR_MESSAGE_ONE_LINE,
                     .attach_error_location_payload =
                         (ErrorMessageMode::ERROR_MESSAGE_ONE_LINE ==
                          ErrorMessageMode::ERROR_MESSAGE_WITH_PAYLOAD),
                     .stability = GetDefaultErrorMessageStability()},
                    &parser_output));

    return ParseTreeSerializer::Serialize(parser_output->script(),
                                          response->mutable_parsed_script());
  } else if (request.has_parse_resume_location()) {
    bool at_end_of_input;
    ParseResumeLocation location =
        ParseResumeLocation::FromProto(request.parse_resume_location());
    GOOGLESQL_RETURN_IF_ERROR(ParseNextScriptStatement(&location, parser_options,
                                             &parser_output, &at_end_of_input));

    response->set_resume_byte_position(location.byte_position());
    return ParseTreeSerializer::Serialize(parser_output->statement(),
                                          response->mutable_parsed_statement());
  } else {
    return ::googlesql_base::UnknownErrorBuilder() << "ParseRequest target not set";
  }

  return absl::OkStatus();
}

size_t GoogleSqlLocalServiceAnalysisImpl::NumRegisteredDescriptorPools() const {
  return registered_descriptor_pools_->NumSavedStates();
}

size_t GoogleSqlLocalServiceAnalysisImpl::NumRegisteredCatalogs() const {
  return registered_catalogs_->NumSavedStates();
}

}  // namespace local_service
}  // namespace googlesql
