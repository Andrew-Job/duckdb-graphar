#define CATCH_CONFIG_MAIN

#include "functions/table/read_edges.hpp"
#include "functions/table/read_vertices.hpp"
#include "readers/edge_table_scan.hpp"
#include "storage/graphar_catalog.hpp"
#include "storage/graphar_schema_entry.hpp"
#include "table_functions_fixture.hpp"
#include "utils/func.hpp"

#include <duckdb/catalog/entry_lookup_info.hpp>
#include <duckdb/common/vector_size.hpp>
#include <duckdb/execution/execution_context.hpp>
#include <duckdb/execution/partition_info.hpp>
#include <duckdb/main/extension_helper.hpp>
#include <duckdb/parallel/thread_context.hpp>
#include <duckdb/planner/filter/expression_filter.hpp>
#include <duckdb/planner/table_filter_set.hpp>
#include <duckdb/storage/statistics/node_statistics.hpp>
#include <duckdb/storage/storage_info.hpp>

#include <algorithm>
#include <array>
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <limits>
#include <random>

using namespace duckdb;
using namespace graphar;

#define TestFixture TableFunctionsFixture<TestType>

TEMPLATE_TEST_CASE_METHOD(TableFunctionsFixture, "ReadEdges Bind and Execute functions edge without property",
                          "[read_edges]", FILE_TYPES_FOR_TEST) {
    const auto graph_path = this->CreateTrialGraph();
    vector<Value> inputs({Value(graph_path)});

    INFO("Path: " + graph_path);

    named_parameter_map_t named_parameters(
        {{"src", Value("Person")}, {"dst", Value("Person")}, {"type", Value("knows")}});
    vector<LogicalType> input_table_types({});
    MockTableFunctionBindInput input(inputs, named_parameters, input_table_types);

    vector<LogicalType> return_types;
    vector<Identifier> names;

    TableFunction read_edges = ReadEdges::GetFunction();

    unique_ptr<FunctionData> bind_data;
    REQUIRE_NOTHROW(bind_data = read_edges.bind(*TestFixture::conn.context, input.bind_input, return_types, names));

    REQUIRE(bind_data != nullptr);
    REQUIRE(return_types == vector<LogicalType>({LogicalType::BIGINT, LogicalType::BIGINT}));
    REQUIRE(names.size() == 2);
    REQUIRE(names[0].GetIdentifierName() == SRC_GID_COLUMN);
    REQUIRE(names[1].GetIdentifierName() == DST_GID_COLUMN);

    TestFixture::conn.BeginTransaction();
    const auto cardinality = ReadEdges::Cardinality(*TestFixture::conn.context, bind_data.get());
    REQUIRE(cardinality->has_estimated_cardinality);
    REQUIRE(cardinality->estimated_cardinality == 7);
    REQUIRE(cardinality->has_max_cardinality);
    REQUIRE(cardinality->max_cardinality == 7);
    TableFunctionInitInput func_init_input(bind_data.get(), vector<column_t>{0, 1}, {}, nullptr);

    unique_ptr<GlobalTableFunctionState> gstate;
    REQUIRE_NOTHROW(gstate = read_edges.init_global(*TestFixture::conn.context, func_init_input));

    ThreadContext thread(*TestFixture::conn.context);
    ExecutionContext exec_context(*TestFixture::conn.context, thread, nullptr);
    unique_ptr<LocalTableFunctionState> lstate;
    if (read_edges.init_local) {
        REQUIRE_NOTHROW(lstate = read_edges.init_local(exec_context, func_init_input, gstate.get()));
    }

    TableFunctionInput func_input(bind_data.get(), lstate.get(), gstate.get());

    DataChunk res;
    res.Initialize(*TestFixture::conn.context, return_types);
    DataChunk tmp;
    tmp.Initialize(*TestFixture::conn.context, return_types);

    REQUIRE_NOTHROW(read_edges.function(*TestFixture::conn.context, func_input, tmp));
    while (tmp.size() > 0) {
        INFO("Size of the result part: " << tmp.size());
        REQUIRE_NOTHROW(res.Append(tmp, VectorAppendMode::ALLOW_RESIZE));
        tmp.Reset();
        REQUIRE_NOTHROW(read_edges.function(*TestFixture::conn.context, func_input, tmp));
    }

    INFO("Checking results");
    REQUIRE(res.size() == 7);
    REQUIRE(res.ColumnCount() == 2);
    std::vector<std::pair<int64_t, int64_t>> actual;
    for (idx_t row = 0; row < res.size(); ++row) {
        const auto src = res.GetValue(0, row);
        const auto dst = res.GetValue(1, row);
        REQUIRE_FALSE(src.IsNull());
        REQUIRE_FALSE(dst.IsNull());
        actual.emplace_back(src.GetValue<int64_t>(), dst.GetValue<int64_t>());
    }
    std::sort(actual.begin(), actual.end());
    const std::vector<std::pair<int64_t, int64_t>> expected{{1, 2}, {1, 3}, {2, 3}, {2, 4}, {3, 4}, {3, 5}, {4, 5}};
    REQUIRE(actual == expected);
    lstate.reset();
    gstate.reset();
    TestFixture::conn.Commit();
}

TEMPLATE_TEST_CASE_METHOD(TableFunctionsFixture, "ReadEdges GetStatistics test", "[read_edges]", FILE_TYPES_FOR_TEST) {
    const auto graph_path = this->CreateTrialGraph();
    vector<Value> inputs({Value(graph_path)});
    named_parameter_map_t named_parameters(
        {{"src", Value("Person")}, {"dst", Value("Person")}, {"type", Value("knows")}});
    vector<LogicalType> input_table_types({});
    MockTableFunctionBindInput input(inputs, named_parameters, input_table_types);

    vector<LogicalType> return_types;
    vector<Identifier> names;

    TableFunction read_edges = ReadEdges::GetFunction();

    unique_ptr<FunctionData> bind_data;
    REQUIRE_NOTHROW(bind_data = read_edges.bind(*TestFixture::conn.context, input.bind_input, return_types, names));
    REQUIRE(bind_data != nullptr);

    auto& read_bind_data = bind_data->Cast<ReadBindData>();

    for (column_t col_idx = 0; col_idx < return_types.size(); col_idx++) {
        unique_ptr<BaseStatistics> stats;
        REQUIRE_NOTHROW(stats = read_edges.statistics(*TestFixture::conn.context, bind_data.get(), col_idx));
        REQUIRE(stats != nullptr);

        REQUIRE(stats->GetType() == return_types[col_idx]);

        const auto& column_name = read_bind_data.GetFlattenPropNames()[col_idx];
        if (column_name == SRC_GID_COLUMN || column_name == DST_GID_COLUMN) {
            REQUIRE_FALSE(stats->CanHaveNull());
            REQUIRE(NumericStats::HasMinMax(*stats));
            REQUIRE(NumericStats::Min(*stats).GetValue<int64_t>() == 0);
            REQUIRE(NumericStats::Max(*stats).GetValue<int64_t>() == 5);
            REQUIRE(stats->GetDistinctCount() == 0);
        }
    }
}

// Unequal endpoint chunk sizes expose incorrect destination partitioning.
TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "ReadEdges scans each single adjacency layout", "[read_edges]") {
    std::vector<VertexData> vertices;
    for (int64_t vid = 0; vid < 8; ++vid) {
        vertices.emplace_back(vid, std::unordered_map<std::string, PropertyValue>{{"id", vid}});
    }
    const std::vector<EdgeData> edges = {{0, 7, {{"weight", int64_t{10}}}}, {2, 1, {{"weight", int64_t{20}}}},
                                         {2, 1, {{"weight", int64_t{20}}}}, {4, 4, {{"weight", int64_t{30}}}},
                                         {6, 0, {{"weight", int64_t{40}}}}, {7, 6, {{"weight", int64_t{50}}}}};
    (void)ExtensionHelper::LoadExtension(this->db, "duckdb_graphar");
    auto setup = this->conn.Query(
        "CREATE TABLE reference_layout_edges AS SELECT "
        "src::BIGINT AS src,dst::BIGINT AS dst,weight::BIGINT AS weight FROM (VALUES "
        "(0,7,10),(2,1,20),(2,1,20),(4,4,30),(6,0,40),(7,6,50)) AS t(src,dst,weight)");
    REQUIRE_FALSE(setup->HasError());
    for (const auto layout : {AdjListType::ordered_by_source, AdjListType::ordered_by_dest,
                              AdjListType::unordered_by_source, AdjListType::unordered_by_dest}) {
        INFO(graphar::AdjListTypeToString(layout));
        EdgesSchema schema("Person", "worksAt", "Company", 2, true, {{"weight", "int64", false, false}}, edges, 8);
        schema.adjacency_types = {layout};
        const auto folder = this->CreateTestGraph("single_layout",
                                                  {{"Person", 3, {{"id", "int64", false, true}}, vertices},
                                                   {"Company", 2, {{"id", "int64", false, true}}, vertices}},
                                                  {schema});
        const auto from = "read_edges('" + folder +
                          "/single_layout.graph.yaml',"
                          " src='Person', type='worksAt', dst='Company')";
        for (const auto* mode : {"duckdb", "arrow"}) {
            setup = this->conn.Query(std::string("SET graphar_internal_reader_type='") + mode + "'");
            REQUIRE_FALSE(setup->HasError());

            const std::string actual =
                "(SELECT _graphArSrcIndex AS src,_graphArDstIndex AS dst,weight FROM " + from + ")";
            for (const auto* where : {"true", "dst IN (1,6) AND weight >= 20", "src IN (0,2,7) AND dst <> 7"}) {
                const auto sql = "WITH got AS (SELECT * FROM " + actual + " WHERE " + where +
                                 "), wanted AS (SELECT * FROM reference_layout_edges WHERE " + where +
                                 ") "
                                 "SELECT count(*) FROM ((SELECT * FROM got EXCEPT ALL SELECT * FROM wanted) "
                                 "UNION ALL (SELECT * FROM wanted EXCEPT ALL SELECT * FROM got))";
                auto result = this->conn.Query(sql);
                INFO(sql);
                if (result->HasError()) {
                    INFO(result->GetError());
                    REQUIRE_FALSE(result->HasError());
                }
                REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
            }
        }
    }
}

// Exercise a borrowed, noncontiguous selection at a nonzero file offset.
TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "Arrow edge property reads preserve window-relative selections",
                 "[read_edges][arrow]") {
    using namespace duckdb::graphar_scan;
    std::vector<VertexData> vertices;
    std::vector<EdgeData> edges;
    constexpr int64_t rows = 12;
    for (int64_t i = 0; i < rows; ++i) {
        vertices.emplace_back(i, std::unordered_map<std::string, PropertyValue>{{"id", i}});
        edges.emplace_back(i, i,
                           std::unordered_map<std::string, PropertyValue>{
                               {"weight", i * 10}, {"label", "selected_edge_label_" + std::to_string(i)}});
    }
    EdgesSchema schema("Person", "knows", "Person", rows, true,
                       {{"weight", "int64", false, false}, {"label", "string", false, false}}, edges, rows);
    schema.adjacency_types = {AdjListType::ordered_by_source};
    const auto folder =
        CreateTestGraph("arrow_selection", {{"Person", rows, {{"id", "int64", false, true}}, vertices}}, {schema});
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    conn.Query("SET graphar_internal_reader_type='arrow'")->ThrowIfError();
    const auto loaded = graphar::GraphInfo::Load(folder + "/arrow_selection.graph.yaml");
    REQUIRE_FALSE(loaded.has_error());
    const auto graph = loaded.value();
    const auto edge = graph->GetEdgeInfo("Person", "knows", "Person");
    conn.context->RunFunctionInTransaction([&] {
        auto& context = *conn.context;
        ScanSpec spec(std::make_shared<ScanMemoryResource>(context));
        spec.output_columns = {2, 3};
        const vector<LogicalType> types{LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
                                        LogicalType::VARCHAR};
        const vector<std::string> names{SRC_GID_COLUMN, DST_GID_COLUMN, "weight", "label"};
        GraphScanLayout layout(context, edge, graph->GetPrefix(), AdjListType::ordered_by_source, types, names, spec,
                               false);
        REQUIRE(layout.groups.size() == 1);
        REQUIRE_FALSE(layout.groups[0].use_duck);
        ThreadContext thread(context);
        ExecutionContext execution(context, thread, nullptr);
        ScanTask task(ChunkTask{0, 0, RowRanges({{0, rows}}, layout.memory.get()), rows});
        std::unique_ptr<Connection> connection;
        std::shared_ptr<graphar::FileSystem> filesystem;
        std::string prefix;
        GroupCursor cursor(execution, layout, layout.groups[0], task, 0, 2, connection, filesystem, prefix, false);
        DataChunk output;
        output.Initialize(context, layout.scan_types);
        SelectionVector selection(3);
        for (int64_t position : {2, 7}) {
            selection.set_index(0, 0);
            selection.set_index(1, 2);
            selection.set_index(2, 4);
            output.Reset();
            cursor.Read(context, output, position, 5, &selection, 3);
            output.SetChildCardinality(3);
            // Reuse selection scratch before consuming the returned values.
            for (idx_t i = 0; i < 3; ++i) selection.set_index(i, 1);
            for (idx_t i = 0; i < 3; ++i) {
                const auto row = position + 2 * static_cast<int64_t>(i);
                REQUIRE(output.GetValue(0, i).GetValue<int64_t>() == row * 10);
                REQUIRE(output.GetValue(1, i).GetValue<std::string>() == "selected_edge_label_" + std::to_string(row));
            }
        }
    });
}

TEST_CASE ("Declared edge totals supply estimates without count files", "[read_edges][metadata]") {
    DuckDB db(nullptr);
    Connection conn(db);
    const auto adjacency = CreateAdjacentList(AdjListType::ordered_by_source, graphar::FileType::PARQUET);
    const auto edge = CreateEdgeInfo("Person", "knows", "Person", 2, 2, 2, true, {adjacency}, {}, "edge/");
    REQUIRE(edge);
    const std::string prefix = "/unused/";
    REQUIRE_FALSE(std::filesystem::exists(prefix + edge->GetVerticesNumFilePath(adjacency->GetType()).value()));
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    conn.context->RunFunctionInTransaction([&] {
        auto& context = *conn.context;
        for (const int64_t count : {int64_t{0}, std::numeric_limits<int64_t>::max()}) {
            const auto metadata = "[[\"Person\",\"knows\",\"Person\"," + std::to_string(count) + "]]";
            const auto declared = CreateGraphInfo("metadata", {}, {edge}, {}, prefix, nullptr,
                                                  {{"graphar_duck.edge_counts.v1", metadata}});
            ReadBindData bind(context);
            ReadEdges::SetBindData(declared, edge, bind);
            const auto stats = ReadEdges::Cardinality(context, &bind);
            REQUIRE(stats->has_estimated_cardinality);
            REQUIRE(stats->estimated_cardinality == static_cast<idx_t>(count));
            REQUIRE_FALSE(stats->has_max_cardinality);
        }
    });
}

TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>,
                 "Graph metadata preserves identity, statistics and scan semantics", "[read_edges][metadata]") {
    constexpr auto adjacency = AdjListType::ordered_by_source;
    const std::vector<VertexData> vertices = {{0, {{"id", int64_t{0}}, {"bucket", int64_t{0}}}},
                                              {1, {{"id", int64_t{1}}, {"bucket", int64_t{1}}}},
                                              {2, {{"id", int64_t{2}}, {"bucket", int64_t{0}}}},
                                              {3, {{"id", int64_t{3}}, {"bucket", int64_t{1}}}}};
    const std::vector<EdgeData> edges = {{0, 1}, {2, 0}, {2, 3}};
    EdgesSchema schema("A_A", "k", "A_A", 2, true, {}, edges, 4);
    schema.adjacency_types = {adjacency};
    const auto folder = CreateTestGraph(
        "edge_totals", {{"A_A", 2, {{"id", "int64", false, true}, {"bucket", "int64", true, false}}, vertices}},
        {schema},
        {{"graphar_duck.edge_counts.v1", "[\n[\"A_A\",\"k\",\"A_A\",3]\n]"},
         {"statistics",
          "- A_A:\n"
          "    id:\n      min: 0\n      max: 3\n      distinct_count: 3\n"
          "    bucket:\n      distinct_count: 2\n"
          "- A_A_k_A_A:\n    _graphArSrcIndex:\n"
          "      min: 0\n      max: 2\n      distinct_count: 2\n"}});
    const auto path = folder + "/edge_totals.graph.yaml";
    const auto loaded = GraphInfo::Load(path);
    REQUIRE_FALSE(loaded.has_error());
    const auto graph = loaded.value();
    const auto edge = GetExactEdgeInfo(*graph, "A_A", "k", "A_A");
    REQUIRE(edge);
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    (void)ExtensionHelper::LoadExtension(db, "parquet");
    auto result = conn.Query("SET graphar_internal_reader_type='duckdb'");
    result->ThrowIfError();
    result = conn.Query("ATTACH '" + path + "' AS declared_counts (TYPE duckdb_graphar)");
    result->ThrowIfError();
    const auto args = "'" + path + "', src='A_A', type='k', dst='A_A'";
    const auto from = "read_edges(" + args + ")";
    result = conn.Query("SELECT count(*) FROM declared_counts.main.A_A_k_A_A");
    result->ThrowIfError();
    REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
    conn.context->RunFunctionInTransaction([&] {
        auto& context = *conn.context;
        auto& catalog = Catalog::GetCatalog(context, Identifier("declared_counts")).Cast<GraphArCatalog>();
        auto& tables = catalog.GetMainSchema().tables;
        for (const bool is_vertex : {true, false}) {
            const auto name = is_vertex ? "A_A" : "A_A_k_A_A";
            const column_t column = is_vertex ? 1 : 0;
            const int64_t max = is_vertex ? 3 : 2;
            auto entry = tables.GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, QualifiedName(name)));
            REQUIRE(entry);
            const auto attached = entry->Cast<GraphArTableEntry>().GetStatistics(context, column);
            REQUIRE(NumericStats::HasMinMax(*attached));
            REQUIRE(NumericStats::Min(*attached).GetValue<int64_t>() == 0);
            REQUIRE(NumericStats::Max(*attached).GetValue<int64_t>() == max);
            if (is_vertex) {
                REQUIRE(attached->GetDistinctCount() == 4);
                REQUIRE_FALSE(attached->CanHaveNull());
                const auto bucket = entry->Cast<GraphArTableEntry>().GetStatistics(context, 2);
                REQUIRE(bucket->GetDistinctCount() == 2);
                REQUIRE(bucket->CanHaveNull());
                REQUIRE_FALSE(NumericStats::HasMinMax(*bucket));
                const auto vid = entry->Cast<GraphArTableEntry>().GetStatistics(context, 0);
                REQUIRE(NumericStats::HasMinMax(*vid));
                REQUIRE(NumericStats::Min(*vid).GetValue<int64_t>() == 0);
                REQUIRE(NumericStats::Max(*vid).GetValue<int64_t>() == 3);
                REQUIRE(vid->GetDistinctCount() == 4);
                REQUIRE_FALSE(vid->CanHaveNull());
            } else {
                REQUIRE(attached->GetDistinctCount() == 2);
                const auto dst = entry->Cast<GraphArTableEntry>().GetStatistics(context, 1);
                REQUIRE(NumericStats::HasMinMax(*dst));
                REQUIRE(NumericStats::Min(*dst).GetValue<int64_t>() == 0);
                REQUIRE(NumericStats::Max(*dst).GetValue<int64_t>() == 3);
                REQUIRE(dst->GetDistinctCount() == 0);
            }

            vector<Value> inputs{Value(path)};
            named_parameter_map_t params{{"type", Value(is_vertex ? "A_A" : "k")}};
            if (!is_vertex) {
                params.emplace("src", Value("A_A"));
                params.emplace("dst", Value("A_A"));
            }
            vector<LogicalType> input_types, return_types;
            vector<Identifier> names;
            MockTableFunctionBindInput input(inputs, params, input_types);
            const auto function = is_vertex ? ReadVertices::GetFunction() : ReadEdges::GetFunction();
            const auto direct_bind = function.bind(context, input.bind_input, return_types, names);
            const auto direct = function.statistics(context, direct_bind.get(), column);
            REQUIRE(NumericStats::HasMinMax(*direct));
            REQUIRE(NumericStats::Min(*direct).GetValue<int64_t>() == 0);
            REQUIRE(NumericStats::Max(*direct).GetValue<int64_t>() == max);
            REQUIRE(direct->GetDistinctCount() == (is_vertex ? 4 : 2));
            REQUIRE_FALSE(direct->CanHaveNull());
            if (is_vertex) {
                const auto bucket = function.statistics(context, direct_bind.get(), 2);
                REQUIRE(bucket->GetDistinctCount() == 2);
                REQUIRE(bucket->CanHaveNull());
                REQUIRE_FALSE(NumericStats::HasMinMax(*bucket));
            }
            const auto vid = function.statistics(context, direct_bind.get(), is_vertex ? 0 : 1);
            REQUIRE(NumericStats::HasMinMax(*vid));
            REQUIRE(NumericStats::Min(*vid).GetValue<int64_t>() == 0);
            REQUIRE(NumericStats::Max(*vid).GetValue<int64_t>() == 3);
            REQUIRE(vid->GetDistinctCount() == (is_vertex ? 4 : 0));
            REQUIRE_FALSE(vid->CanHaveNull());
        }
        ReadBindData bind(context);
        ReadEdges::SetBindData(graph, edge, bind);
        auto& counts = bind.GetCounts();
        {
            GraphArCounts::Reader reader(context, counts);
            REQUIRE(reader.EdgeCount(adjacency, 0) == 1);
            REQUIRE_FALSE(ReadEdges::Cardinality(context, &bind)->has_max_cardinality);
        }
        {
            GraphArCounts::Reader reader(context, counts);
            REQUIRE(reader.EdgeCount(adjacency, 0) == 1);
            REQUIRE(reader.EdgeCount(adjacency, 1) == 2);
        }
        const auto verified = ReadEdges::Cardinality(context, &bind);
        REQUIRE(verified->has_estimated_cardinality);
        REQUIRE(verified->estimated_cardinality == 3);
        REQUIRE(verified->has_max_cardinality);
        REQUIRE(verified->max_cardinality == 3);
    });

    result = conn.Query(
        "SELECT estimated_size FROM duckdb_tables() WHERE database_name='declared_counts' "
        "AND table_name='A_A_k_A_A'");
    result->ThrowIfError();
    REQUIRE(result->Collection().Count() == 1);
    REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
    for (const auto& sql :
         {"SELECT count(*) FROM " + from + " WHERE _graphArSrcIndex=0",
          std::string("SELECT count(*) FROM declared_counts.main.A_A_k_A_A "
                      "WHERE _graphArSrcIndex=0"),
          "SELECT count(*) FROM read_hop(" + args + ", vid=0)", "SELECT count(*) FROM two_hop(" + args + ", vid=0)",
          "SELECT count(*) FROM read_hop_filtered(" + args + ", vid=0, edge_filter='true')",
          std::string("SELECT count(*) FROM read_hop('A_A_k_A_A', "
                      "catalog='declared_counts', vid=0)")}) {
        INFO(sql);
        result = conn.Query(sql);
        result->ThrowIfError();
        REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
    }
}

TEST_CASE ("Declared edge totals match relation identities", "[read_edges][metadata]") {
    const auto adjacency = CreateAdjacentList(AdjListType::ordered_by_source, graphar::FileType::PARQUET);
    const auto edge = CreateEdgeInfo("A_A", "k", "A_A", 2, 2, 2, true, {adjacency}, {}, "edge/first/");
    const auto other = CreateEdgeInfo("A", "A_k_A", "A", 2, 2, 2, true, {adjacency}, {}, "edge/second/");
    REQUIRE(edge);
    REQUIRE(other);
    const std::unordered_map<std::string, std::string> metadata = {
        {"graphar_duck.edge_counts.v1", R"([["A_A","k","A_A",0],["A","A_k_A","A",7]])"}};
    const auto graph = CreateGraphInfo("metadata", {}, {edge}, {}, "/unused/", nullptr, metadata);
    const auto other_graph = CreateGraphInfo("metadata", {}, {other}, {}, "/unused/", nullptr, metadata);
    REQUIRE(GetExactEdgeInfo(*graph, "A_A", "k", "A_A") == edge);
    REQUIRE(GetExactEdgeInfo(*other_graph, "A", "A_k_A", "A") == other);
    REQUIRE(GetEdgeTableName(*edge) == GetEdgeTableName(*other));
    const auto totals = GraphArCounts::ReadEdgeTotals(*graph);
    GraphArCounts first(Allocator::DefaultAllocator(), edge, *graph, &totals);
    GraphArCounts second(Allocator::DefaultAllocator(), other, *other_graph);
    REQUIRE(first.KnownTotal() == 0);
    REQUIRE(second.KnownTotal() == 7);
}

TEST_CASE ("Statistics match their relations", "[read_edges][metadata]") {
    const auto properties =
        CreatePropertyGroup({Property("weight", DataType::TypeNameToDataType("int64"), true, false),
                             Property("key2", DataType::TypeNameToDataType("int64"), true, false),
                             Property("bucket", DataType::TypeNameToDataType("int64"), false, true)},
                            graphar::FileType::PARQUET);
    REQUIRE(properties);
    const auto vertex = CreateVertexInfo("A_A", 2, {properties});
    const auto adjacency = CreateAdjacentList(AdjListType::ordered_by_source, graphar::FileType::PARQUET);
    const auto edge = CreateEdgeInfo("A_A", "k", "A_A", 2, 2, 2, true, {adjacency}, {properties});
    REQUIRE(vertex);
    REQUIRE(edge);
    const std::unordered_map<std::string, std::string> metadata = {
        {"statistics",
         "- A_A:\n    weight:\n      min: 2\n      max: 8\n"
         "- A_A_k_A_A:\n    weight:\n      min: 20\n      max: 20\n      distinct_count: 1\n"
         "    bucket:\n      min: 0\n      max: 4\n      distinct_count: 2oops\n"}};
    const auto unique_graph = CreateGraphInfo("metadata", {vertex}, {edge}, {}, "/unused/", nullptr, metadata);
    ReadBindData unique_bind(Allocator::DefaultAllocator());
    ReadEdges::SetBindData(unique_graph, edge, unique_bind);
    unique_bind.LoadStatistics();
    DuckDB db(nullptr);
    Connection conn(db);
    const auto weight = unique_bind.GetStatistics(*conn.context, 2);
    REQUIRE(NumericStats::HasMinMax(*weight));
    REQUIRE(NumericStats::Min(*weight).GetValue<int64_t>() == 20);
    REQUIRE(NumericStats::Max(*weight).GetValue<int64_t>() == 20);
    REQUIRE(weight->GetDistinctCount() == 1);
    REQUIRE_FALSE(weight->CanHaveNull());
    const auto edge_key = unique_bind.GetStatistics(*conn.context, 3);
    REQUIRE(edge_key->GetDistinctCount() == 0);
    REQUIRE_FALSE(edge_key->CanHaveNull());
    const auto bucket = unique_bind.GetStatistics(*conn.context, 4);
    REQUIRE(bucket->GetDistinctCount() == 0);
    REQUIRE(bucket->CanHaveNull());
    REQUIRE(NumericStats::HasMinMax(*bucket));
    REQUIRE(NumericStats::Max(*bucket).GetValue<int64_t>() == 4);

    // Multiple primary flags do not prove any individual property's uniqueness.
    // This graph deliberately has no physical count files.
    ReadBindData vertex_bind(Allocator::DefaultAllocator());
    ReadVertices::SetBindData(unique_graph, vertex, vertex_bind);
    vertex_bind.LoadStatistics();
    const auto vertex_key = vertex_bind.GetStatistics(*conn.context, 1);
    REQUIRE(vertex_key->GetDistinctCount() == 0);
    REQUIRE_FALSE(vertex_key->CanHaveNull());
    REQUIRE(NumericStats::Min(*vertex_key).GetValue<int64_t>() == 2);
    REQUIRE(NumericStats::Max(*vertex_key).GetValue<int64_t>() == 8);
    REQUIRE(vertex_bind.GetStatistics(*conn.context, 2)->GetDistinctCount() == 0);
}

TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "Edge estimates sample unread coverage within each stratum",
                 "[read_edges][metadata]") {
    constexpr auto adjacency = AdjListType::ordered_by_source;
    constexpr int64_t n = 15;  // eight partitions, the last has one vertex
    std::vector<VertexData> vertices;
    for (int64_t vid = 0; vid < n; ++vid) {
        vertices.emplace_back(vid, std::unordered_map<std::string, PropertyValue>{{"id", vid}});
    }
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    for (int scenario = 0; scenario < 3; ++scenario) {
        CAPTURE(scenario);
        std::vector<EdgeData> edges;
        for (int64_t vid = 0; vid < n; ++vid) {
            const auto partition = vid / 2;
            const bool high = scenario == 0 ? partition < 2 : scenario == 1 ? partition >= 2 : partition == 0;
            for (int64_t j = 0; j < (high ? 32 : 1); ++j) edges.emplace_back(vid, (vid + j) % n);
        }
        EdgesSchema schema("Person", "knows", "Person", 256, true, {}, edges, n);
        schema.adjacency_types = {adjacency};
        const auto folder =
            CreateTestGraph("stratified", {{"Person", 2, {{"id", "int64", false, true}}, vertices}}, {schema});
        const auto loaded = GraphInfo::Load(folder + "/stratified.graph.yaml");
        REQUIRE_FALSE(loaded.has_error());
        const auto graph = loaded.value();
        const auto edge = graph->GetEdgeInfo("Person", "knows", "Person");
        conn.context->RunFunctionInTransaction([&] {
            auto& context = *conn.context;
            ReadBindData bind(context);
            ReadEdges::SetBindData(graph, edge, bind);
            GraphArCounts::Reader reader(context, bind.GetCounts());
            // The cached first stratum is either entirely known, with very
            // different degree from the remainder, or only its high-degree
            // partition is known. The unread sample must exclude that partition.
            reader.EdgeCount(adjacency, 0);
            if (scenario != 2) reader.EdgeCount(adjacency, 1);
            const auto estimate = ReadEdges::Cardinality(context, &bind);
            REQUIRE(estimate->has_estimated_cardinality);
            REQUIRE(estimate->estimated_cardinality == static_cast<idx_t>(edges.size()));
            REQUIRE_FALSE(estimate->has_max_cardinality);
            REQUIRE_FALSE(bind.GetCounts().KnownTotal());
            const auto exact = ReadEdges::Cardinality(context, &bind);
            REQUIRE(exact->has_max_cardinality);
            REQUIRE(exact->max_cardinality == static_cast<idx_t>(edges.size()));
            REQUIRE(exact->estimated_cardinality == exact->max_cardinality);
        });
    }
}

TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "Edge sampling progresses after a failed rejection draw",
                 "[read_edges][metadata]") {
    constexpr auto adjacency = AdjListType::ordered_by_source;
    constexpr int64_t stratum_size = 40;
    constexpr int64_t n = 4 * stratum_size;
    std::vector<VertexData> vertices;
    std::vector<EdgeData> edges;
    for (int64_t vid = 0; vid < n; ++vid) {
        vertices.emplace_back(vid, std::unordered_map<std::string, PropertyValue>{{"id", vid}});
        edges.emplace_back(vid, (vid + 1) % n);
    }
    EdgesSchema schema("Person", "knows", "Person", 8, true, {}, edges, n);
    schema.adjacency_types = {adjacency};
    const auto folder =
        CreateTestGraph("sampling_progress", {{"Person", 1, {{"id", "int64", false, true}}, vertices}}, {schema});
    const auto loaded = GraphInfo::Load(folder + "/sampling_progress.graph.yaml");
    REQUIRE_FALSE(loaded.has_error());
    const auto graph = loaded.value();
    const auto edge = graph->GetEdgeInfo("Person", "knows", "Person");
    // Construct an adversarial cache for the actual fixture path and RNG.
    // Five unread partitions are beyond the first fallback window and outside
    // all 16 rejection draws, regardless of the Boost/STL implementation.
    auto seed = boost::hash<std::string>{}(graph->GetPrefix());
    boost::hash_combine(seed, edge->GetSrcType());
    boost::hash_combine(seed, edge->GetEdgeType());
    boost::hash_combine(seed, edge->GetDstType());
    boost::hash_combine(seed, static_cast<int>(adjacency));
    std::minstd_rand rng(seed);
    std::uniform_int_distribution<int64_t> draw(0, stratum_size - 1);
    std::array<bool, stratum_size> probed{}, unread{};
    for (int i = 0; i < 16; ++i) probed[draw(rng)] = true;
    int missing = 0;
    for (int64_t chunk = stratum_size - 1; chunk >= 16 && missing < 5; --chunk) {
        if (probed[chunk]) continue;
        unread[chunk] = true;
        ++missing;
    }
    REQUIRE(missing == 5);
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    conn.context->RunFunctionInTransaction([&] {
        auto& context = *conn.context;
        ReadBindData bind(context);
        ReadEdges::SetBindData(graph, edge, bind);
        auto& counts = bind.GetCounts();
        GraphArCounts::Reader reader(context, counts);
        for (int64_t chunk = 0; chunk < n; ++chunk) {
            if (chunk < stratum_size && unread[chunk]) continue;
            REQUIRE(reader.EdgeCount(adjacency, chunk) == 1);
        }
        // First callback exhausts rejection and the first fallback window.
        // The next two windows cover the rest of the incomplete stratum.
        auto estimate = ReadEdges::Cardinality(context, &bind);
        REQUIRE(estimate->has_estimated_cardinality);
        REQUIRE_FALSE(estimate->has_max_cardinality);
        REQUIRE(estimate->estimated_cardinality == static_cast<idx_t>(n - missing));
        for (int i = 0; i < 2 && estimate->estimated_cardinality != static_cast<idx_t>(n); ++i) {
            estimate = ReadEdges::Cardinality(context, &bind);
            REQUIRE(estimate->has_estimated_cardinality);
            REQUIRE_FALSE(estimate->has_max_cardinality);
        }
        REQUIRE(estimate->estimated_cardinality == static_cast<idx_t>(n));
        REQUIRE_FALSE(counts.KnownTotal());
        // One newly sampled partition leaves four unread counts; the next
        // call can publish the verified total via the existing exact path.
        const auto exact = ReadEdges::Cardinality(context, &bind);
        REQUIRE(exact->has_max_cardinality);
        REQUIRE(exact->max_cardinality == static_cast<idx_t>(n));
        REQUIRE(exact->estimated_cardinality == static_cast<idx_t>(n));
        REQUIRE(counts.KnownTotal(true) == n);
    });
}

TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "Generated endpoint statistics use heterogeneous vertex domains",
                 "[read_edges][metadata]") {
    constexpr auto adjacency = AdjListType::ordered_by_source;
    const std::vector<VertexData> src = {
        {0, {{"id", int64_t{10}}}}, {1, {{"id", int64_t{20}}}}, {2, {{"id", int64_t{30}}}}};
    const std::vector<VertexData> dst = {{0, {{"id", int64_t{10}}}}};
    EdgesSchema schema("A", "k", "B", 8, true, {}, {{0, 0}, {2, 0}, {2, 0}}, 3);
    schema.adjacency_types = {adjacency};
    const auto folder = CreateTestGraph(
        "vid_domains", {{"A", 2, {{"id", "int64", false, true}}, src}, {"B", 2, {{"id", "int64", false, true}}, dst}},
        {schema});
    const auto loaded = GraphInfo::Load(folder + "/vid_domains.graph.yaml");
    REQUIRE_FALSE(loaded.has_error());
    const auto graph = loaded.value();
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    conn.context->RunFunctionInTransaction([&] {
        auto& context = *conn.context;
        ReadBindData bind(context);
        ReadEdges::SetBindData(graph, graph->GetEdgeInfo("A", "k", "B"), bind);
        for (column_t column = 0; column < 2; ++column) {
            const auto stats = bind.GetStatistics(context, column);
            REQUIRE_FALSE(stats->CanHaveNull());
            REQUIRE(NumericStats::HasMinMax(*stats));
            REQUIRE(NumericStats::Min(*stats).GetValue<int64_t>() == 0);
            REQUIRE(NumericStats::Max(*stats).GetValue<int64_t>() == (column == 0 ? 2 : 0));
            REQUIRE(stats->GetDistinctCount() == 0);
        }
        REQUIRE_FALSE(bind.GetCounts().KnownTotal());
        ReadBindData vertex(context);
        ReadVertices::SetBindData(graph, graph->GetVertexInfo("B"), vertex);
        const auto stats = vertex.GetStatistics(context, 0);
        REQUIRE(NumericStats::HasMinMax(*stats));
        REQUIRE(NumericStats::Min(*stats).GetValue<int64_t>() == 0);
        REQUIRE(NumericStats::Max(*stats).GetValue<int64_t>() == 0);
        REQUIRE(stats->GetDistinctCount() == 1);
    });
}

// Ordered output batches must be smaller than a physical GraphAr file without
// changing row order, including for the shared vertex scan implementation.
TEST_CASE_METHOD(BasicGrapharFixture<FileTypeParquet>, "Ordered graph scans subdivide output batches",
                 "[read_edges][read_vertices][copy]") {
    constexpr int64_t batch = DEFAULT_ROW_GROUP_SIZE;
    constexpr int64_t partition_rows = 2 * batch;
    constexpr idx_t second_partition = 1 + (partition_rows - 1) / (batch - STANDARD_VECTOR_SIZE + 1);
    constexpr int64_t n = 2 * partition_rows;
    std::vector<VertexData> vertices;
    std::vector<EdgeData> edges;
    vertices.reserve(n);
    edges.reserve(n);
    for (int64_t vid = 0; vid < n; ++vid) {
        vertices.emplace_back(vid, std::unordered_map<std::string, PropertyValue>{{"id", vid}});
        edges.emplace_back(vid, (vid + 1) % n, std::unordered_map<std::string, PropertyValue>{{"weight", vid}});
    }
    EdgesSchema schema("Person", "knows", "Person", partition_rows, true, {{"weight", "int64", false, false}},
                       std::move(edges), n);
    schema.adjacency_types = {AdjListType::ordered_by_source};
    const auto folder = CreateTestGraph(
        "output_batches", {{"Person", partition_rows, {{"id", "int64", false, true}}, std::move(vertices)}},
        {std::move(schema)});
    const auto path = folder + "/output_batches.graph.yaml";
    (void)ExtensionHelper::LoadExtension(db, "duckdb_graphar");
    (void)ExtensionHelper::LoadExtension(db, "parquet");
    auto query = [&](const std::string& sql) {
        INFO(sql);
        auto result = conn.Query(sql);
        result->ThrowIfError();
        return result;
    };
    query("SET preserve_insertion_order=true");
    for (const std::string mode : {"duckdb", "arrow"}) {
        CAPTURE(mode);
        query("SET graphar_internal_reader_type='" + mode + "'");
        query("SET threads=1");
        for (bool edge : {true, false}) {
            CAPTURE(edge);
            auto fun = edge ? ReadEdges::GetFunction() : ReadVertices::GetFunction();
            vector<Value> inputs{Value(path)};
            named_parameter_map_t params{{"type", Value(edge ? "knows" : "Person")}};
            if (edge) {
                params.emplace("src", Value("Person"));
                params.emplace("dst", Value("Person"));
            }
            vector<LogicalType> input_types, types;
            vector<Identifier> names;
            MockTableFunctionBindInput bind_input(inputs, params, input_types);
            conn.BeginTransaction();
            auto bind = fun.bind(*conn.context, bind_input.bind_input, types, names);
            vector<column_t> columns;
            for (idx_t i = 0; i < types.size(); ++i) columns.push_back(i);
            for (bool filtered : {false, true}) {
                CAPTURE(filtered);
                TableFilterSet filters;
                if (filtered) {
                    // Exclude the first property value to exercise the batch size boundary
                    // with a partial vector.
                    filters.PushFilter(
                        ProjectionIndex(edge ? 2 : 1),
                        ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_NOTEQUAL, Value::BIGINT(0)));
                }
                TableFunctionInitInput init(bind.get(), columns, {}, filtered ? &filters : nullptr);
                for (bool copy_batches : {false, true}) {
                    CAPTURE(copy_batches);
                    auto global = fun.init_global(*conn.context, init);
                    ThreadContext thread(*conn.context);
                    ExecutionContext execution(*conn.context, thread, nullptr);
                    // Direct callback invocation has no pipeline. In that case
                    // normal initialization must retain the physical batch IDs.
                    // Exercise the same scan/queue path with COPY subdivision
                    // explicitly selected as well; real SQL below uses the sink.
                    unique_ptr<LocalTableFunctionState> local;
                    if (copy_batches) {
                        auto& layout = edge ? static_cast<graphar_scan::GraphScanLayout&>(
                                                  global->Cast<graphar_scan::EdgeTableScanGlobal>())
                                            : static_cast<graphar_scan::GraphScanLayout&>(
                                                  global->Cast<graphar_scan::VertexTableScanGlobal>());
                        local = make_uniq<graphar_scan::GraphScanLocal>(execution, layout, std::nullopt, true);
                    } else {
                        local = fun.init_local(execution, init, global.get());
                    }
                    TableFunctionInput input(bind.get(), local.get(), global.get());
                    const auto partition_info = OperatorPartitionInfo::BatchIndex(DEFAULT_ROW_GROUP_SIZE);
                    TableFunctionGetPartitionInput partition(bind.get(), local.get(), global.get(), partition_info);
                    DataChunk output;
                    output.Initialize(*conn.context, types);
                    std::vector<std::pair<idx_t, idx_t>> batches;
                    for (;;) {
                        output.Reset();
                        fun.function(*conn.context, input, output);
                        if (!output.size()) break;
                        const auto index = fun.get_partition_data(*conn.context, partition).batch_index;
                        if (batches.empty() || batches.back().first != index) {
                            if (!batches.empty()) REQUIRE(index > batches.back().first);
                            batches.emplace_back(index, 0);
                        }
                        batches.back().second += output.size();
                    }
                    const auto first_rows = static_cast<idx_t>(partition_rows - (filtered ? 1 : 0));
                    if (copy_batches) {
                        const std::vector<std::pair<idx_t, idx_t>> expected = {
                            {0, static_cast<idx_t>(batch - (filtered ? 1 : 0))},
                            {1, batch},
                            {second_partition, batch},
                            {second_partition + 1, batch}};
                        REQUIRE(batches == expected);
                    } else {
                        const std::vector<std::pair<idx_t, idx_t>> expected = {{0, first_rows}, {1, partition_rows}};
                        REQUIRE(batches == expected);
                    }
                    local.reset();
                    global.reset();
                }
            }
            conn.Commit();
        }
        query("SET threads=4");
        for (bool edge : {true, false}) {
            const std::string vid = edge ? "_graphArSrcIndex" : "_graphArVertexIndex";
            const auto from = edge ? "read_edges('" + path + "',src='Person',dst='Person',type='knows')"
                                   : "read_vertices('" + path + "',type='Person')";
            const std::string values =
                edge ? "i AS _graphArSrcIndex, (i+1)%" + std::to_string(n) + " AS _graphArDstIndex, i AS weight"
                     : "i AS _graphArVertexIndex, i AS id";
            for (const std::string format : {"parquet", "csv"}) {
                // The same ordered batch sink is used for both formats.
                // Cover CSV for edges; vertex policy is already covered by Parquet.
                if (format == "csv" && !edge) continue;
                for (bool filtered : {false, true}) {
                    const auto out =
                        folder + "/" + mode + (edge ? "_edge" : "_vertex") + (filtered ? "_filtered." : ".") + format;
                    const auto where = filtered ? " WHERE " + vid + "%3<>0" : "";
                    query("COPY (SELECT * FROM " + from + where + ") TO '" + out + "' (FORMAT " + format +
                          (format == "csv" ? ", HEADER true)" : ")"));
                    const auto reader =
                        format == "csv"
                            ? "read_csv('" + out +
                                  "', header=true, columns={"
                                  "'_graphArSrcIndex':'BIGINT','_graphArDstIndex':'BIGINT','weight':'BIGINT'})"
                            : "read_parquet('" + out + "')";
                    // Row numbers make the comparison order-sensitive, not just a multiset check.
                    auto result = query("WITH got AS (SELECT *, row_number() OVER () AS rn FROM " + reader +
                                        "), wanted AS (SELECT " + values + ", row_number() OVER () AS rn FROM range(" +
                                        std::to_string(n) + ") t(i)" + (filtered ? " WHERE i%3<>0" : "") +
                                        ") SELECT count(*) FROM ((SELECT * FROM got EXCEPT ALL SELECT * FROM wanted) "
                                        "UNION ALL (SELECT * FROM wanted EXCEPT ALL SELECT * FROM got))");
                    REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
                }
            }
            // Two workers and two partitions keep the physical files unsplit.
            // Every physical task in these cases emits more than one row group
            // (except the unfiltered case, which emits exactly two). Retain
            // those task boundaries for table writes instead of subdividing
            // them into sub-row-group collections.
            query("SET threads=2");
            const std::string property = edge ? "weight" : "id";
            const std::pair<std::string, std::string> predicates[] = {
                {"", ""}, {" WHERE " + property + "<>0", " WHERE i<>0"}, {" WHERE " + vid + "%3<>0", " WHERE i%3<>0"}};
            for (const auto& [where, reference_where] : predicates) {
                CAPTURE(where);
                const auto select = "SELECT * FROM " + from + where;
                query("CREATE TEMP TABLE batch_ctas AS " + select);
                query("CREATE TEMP TABLE batch_insert AS SELECT * FROM batch_ctas LIMIT 0");
                query("INSERT INTO batch_insert " + select);
                for (const std::string table : {"batch_ctas", "batch_insert"}) {
                    auto result = query("WITH wanted AS (SELECT " + values + " FROM range(" + std::to_string(n) +
                                        ") t(i)" + reference_where + ") SELECT count(*) FROM ((SELECT * FROM " + table +
                                        " EXCEPT ALL SELECT * FROM wanted) UNION ALL (SELECT * FROM wanted "
                                        "EXCEPT ALL SELECT * FROM " +
                                        table + "))");
                    REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
                    auto groups =
                        query("SELECT count(DISTINCT row_group_id) FROM pragma_storage_info('" + table + "')");
                    REQUIRE(groups->Collection().GetValue(0, 0).GetValue<int64_t>() <= n / batch);
                    query("DROP TABLE " + table);
                }
            }
            query("SET threads=4");
        }
    }
}
