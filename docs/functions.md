# Function index

## Scalar Functions

- `duckdb_graphar_finalize_s3() → BOOLEAN` — process-wide S3 finalization.
  See the [S3 lifecycle guide](s3.md#6-finalize-arrow-s3-before-process-shutdown).

## Table Functions

| Function | Description |
|---|---|
| [read_vertices](#read_vertices) | Returns vertices of a given type |
| [read_edges](#read_edges) | Returns edges of a given relationship |
| [degree](#degree) | Returns vertex in/out degrees |
| [two_hop](#two_hop) | Returns the topology of a two-hop edge neighborhood |
| [read_hop](#read_hop) | Returns a two-hop edge neighborhood with properties |
| [read_hop_filtered](#read_hop_filtered) | Returns a two-hop edge neighborhood with a traversal predicate |
| [shortest_path](#shortest_path) | Returns the shortest path between two vertices |
| [graphar_info](#graphar_info) | Returns extension build information |

### read_vertices

#### Signatures
```sql
TABLE read_vertices(VARCHAR graph_path, type VARCHAR);
```

#### DESCRIPTION
Reads and returns a vertex table from a GraphAr dataset.

`graph_path` - Path to the GraphAr YAML schema file describing the graph. \
`type` - The name of the vertex type to load (as defined in the schema).

The function returns `_graphArVertexIndex` (`BIGINT`) and the vertex properties.
The internal GraphAr ID is distinct from any application key stored as a property.

#### Examples
```sql
SELECT *
FROM read_vertices('data/snap-musae-github/graphar/Git.graph.yaml', type='Person');
-- Internal vertex ID and all vertex properties.
```

### read_edges

#### Signature

```sql
TABLE read_edges(VARCHAR graph_path, src VARCHAR, type VARCHAR, dst VARCHAR);
```

#### Description

Returns the edges of a relationship in a GraphAr dataset. `graph_path` is the
GraphInfo YAML path; `src`, `type`, and `dst` are named arguments identifying
its source vertex type, edge type, and destination vertex type. The vertex
types may differ.

Each row represents one stored edge, with `_graphArSrcIndex` and
`_graphArDstIndex` (`BIGINT`) and the declared edge properties. Parallel edges
are retained. Internal vertex IDs belong to their respective vertex types;
they are not necessarily the application's vertex keys. The same columns are
available from the edge tables of an attached GraphAr catalog. Use `ORDER BY`
when a specific row order is required.

#### Optional column statistics

GraphInfo `extra_info` accepts a `statistics` value, a YAML sequence of
relation-to-column mappings:

```yaml
- Person:
    age:
      min: 0
      max: 120
      distinct_count: 110
```

`min` and `max` must bound all non-NULL values of an integer column.
`distinct_count` is an estimate of the number of distinct non-NULL values.

#### Optional edge cardinality metadata

Declare edge totals in the graph YAML's `extra_info` sequence using the
extension-specific key `graphar_duck.edge_counts.v1`:

```yaml
extra_info:
  - key: graphar_duck.edge_counts.v1
    value: |-
      [
        ["Person", "knows", "Person", 13],
        ["Person", "likes", "Post", 0]
      ]
```

The JSON string contains `[source type, edge type, destination type, count]`
records. Labels are case-sensitive strings; counts are non-negative signed
64-bit integers. The key must occur at most once in `extra_info`. Totals must
describe the completed graph.

#### Examples

```sql
SELECT *
FROM read_edges('data/snap-musae-github/graphar/Git.graph.yaml',
                src='Person', type='knows', dst='Person');

-- Outgoing edges of selected vertices.
SELECT _graphArSrcIndex, _graphArDstIndex
FROM read_edges('data/snap-musae-github/graphar/Git.graph.yaml',
                src='Person', type='knows', dst='Person')
WHERE _graphArSrcIndex IN (1, 10, 42);

-- Incoming edges; use the destination layout when selected and available.
SELECT _graphArSrcIndex, _graphArDstIndex
FROM read_edges('data/snap-musae-github/graphar/Git.graph.yaml',
                src='Person', type='knows', dst='Person')
WHERE _graphArDstIndex = 42;
```

The following attached-table example selects a batch of vertices and preserves
roots with no matching neighbors:

```sql
ATTACH 'data/snap-musae-github/graphar/Git.graph.yaml'
AS git (TYPE duckdb_graphar);

WITH basis(vid) AS (VALUES (1::BIGINT), (10::BIGINT), (42::BIGINT)),
     neighbors AS (
         SELECT _graphArSrcIndex AS src, _graphArDstIndex AS dst
         FROM git.main.Person_knows_Person
         WHERE _graphArSrcIndex IN (SELECT vid FROM basis)
     )
SELECT b.vid, n.dst
FROM basis b
LEFT JOIN neighbors n ON b.vid = n.src;
```

### degree

#### Signatures
```sql
TABLE degree(VARCHAR graph_path, src VARCHAR, type VARCHAR, dst VARCHAR);
```

#### DESCRIPTION
Returns the in-degree and out-degree of every vertex of the given source vertex type.

`graph_path` - Path to the GraphAr YAML schema file describing the **graph**. \
`src` - The name of the source vertex type. \
`type` - The name of the edge type to load (as defined in the schema). \
`dst` - The name of the destination vertex type.

The function returns one row per vertex with three columns:

| Column               | Type     | Description                                            |
|----------------------|----------|--------------------------------------------------------|
| `_graphArVertexIndex`| `BIGINT` | The vertex id                                          |
| `out_degree`         | `BIGINT` | Out-degree; `NULL` if the edge has no `ordered_by_source` adj-list |
| `in_degree`          | `BIGINT` | In-degree; `NULL` if the edge has no `ordered_by_dest` adj-list or connects different vertex types |

#### Examples
```sql
SELECT *
FROM degree('data/snap-musae-github/graphar/Git.graph.yaml', src='Person', type='knows', dst='Person');
-- One row per vertex: _graphArVertexIndex, out_degree, in_degree

SELECT _graphArVertexIndex, out_degree
FROM degree('data/snap-musae-github/graphar/Git.graph.yaml', src='Person', type='knows', dst='Person')
WHERE _graphArVertexIndex = 42;
-- Out-degree of vertex 42

SELECT max(out_degree)
FROM degree('data/snap-musae-github/graphar/Git.graph.yaml', src='Person', type='knows', dst='Person');
-- Maximum out-degree among all vertices
```

### two_hop

#### Call forms

```sql
-- GraphInfo YAML; dst defaults to src.
two_hop(graph_path, src='Person', type='knows', vid=42)
two_hop(graph_path, src='Person', type='knows', dst='Person', vids=[1, 10])
-- EdgeInfo YAML.
two_hop(edgePath=edge_path, vid=42)
-- Attached edge table.
two_hop(edge_table_name, catalog='git', vids=[1, 10])
```

#### Description

Returns the two-hop **edge neighborhood** of one or more root vertices.
The input relationship must have the same source and destination vertex type
and an ordered adjacency list for the requested direction. The result contains only
`_graphArSrcIndex` and `_graphArDstIndex`, both `BIGINT`.

The root selector is shared by the hop functions: `vid` is a `BIGINT`, and
`vids` is a `LIST(BIGINT)` with no NULL elements. Supply either one;
if both are non-NULL, `vids` takes precedence. All three hop functions deduplicate
roots, and an empty list returns no rows.

`direction` is `out` (default, requires `ordered_by_source`) or `in` (requires
`ordered_by_dest`). The returned columns always represent the original directed
edge. `excluded_vids` is an optional `LIST(BIGINT)` without NULL elements.
Excluded vertices are removed from the root set and cannot be reached or
expanded; no returned edge has an excluded endpoint.

The result contains the edges incident to the roots, followed by the edges
incident to the distinct neighbors that are not roots.

**This is not a table of length-two paths.** Each row is a single stored edge,
not a `(root, intermediate, target)` triple. For example, with edges `A → C`,
`B → C`, `C → D`, roots `[A, B]` return those three edges, not two copies of
`C → D`. To compute per-root paths, use an edge self-join (see below).

An outer `WHERE` filters the returned edges and does not change which vertices
are expanded. Use [read_hop_filtered](#read_hop_filtered) for that.

#### Examples

```sql
SELECT *
FROM two_hop(edgePath='data/snap-musae-github/graphar/Person_knows_Person.edge.yaml',
             vid=42);

SELECT *
FROM two_hop('data/snap-musae-github/graphar/Git.graph.yaml',
             src='Person', type='knows', vids=[1, 10]);

-- After attaching the graph as git.
SELECT * FROM two_hop('Person_knows_Person', catalog='git', vid=42);
```

### read_hop

#### Call forms

```sql
read_hop(graph_path, src='Person', type='knows', vid=42)
read_hop(edgePath=edge_path, vids=[1, 10])
read_hop(edge_table_name, catalog='git', vid=42)
```

#### Description

Returns the same two-hop edge neighborhood as `two_hop`, including edge
properties. The `direction`, `excluded_vids`, `vid`/`vids` arguments and
requirements are the same as for `two_hop`; the graph-path form defaults `dst`
to `src`.

#### Example

```sql
SELECT *
FROM read_hop('data/snap-musae-github/graphar/Git.graph.yaml',
              src='Person', type='knows', vid=42)
WHERE _graphArDstIndex <> 100;
```

### read_hop_filtered

#### Call forms

```sql
read_hop_filtered(graph_path, src='Person', type='knows', vid=42,
                  edge_filter='SQL boolean expression')
read_hop_filtered(edgePath=edge_path, vid=42,
                  edge_filter='SQL boolean expression')
read_hop_filtered(edge_table_name, catalog='git', vids=[1, 10],
                  edge_filter='SQL boolean expression')
```

#### Description

Returns the same two-hop edge neighborhood as `read_hop`, restricted by a
traversal predicate. The arguments are the same as for `read_hop`.

`edge_filter` is a required non-NULL `VARCHAR` argument containing a scalar SQL
boolean expression over edge columns. Subqueries, parameter placeholders,
aggregate or window expressions and correlated references are not supported.

The predicate applies to the edges of **both** hops: only qualifying first-hop
edges contribute neighbors. An outer `WHERE` filters the result only.

#### Examples

```sql
-- Exclude a small set of vertices from the induced traversal subgraph.
-- Both endpoints must be allowed, on both hops.
SELECT *
FROM read_hop_filtered('data/snap-musae-github/graphar/Git.graph.yaml',
                       src='Person', type='knows', vids=[1, 10],
                       excluded_vids=[100, 200], edge_filter='true');

-- The root's outgoing edges contribute to the frontier but are hidden
-- from the result by the outer WHERE.
SELECT *
FROM read_hop_filtered('Person_knows_Person', catalog='git', vid=42,
                       edge_filter='_graphArDstIndex <> 100')
WHERE _graphArSrcIndex <> 42;

-- Incoming two-hop neighborhood with vertex exclusions.
SELECT *
FROM read_hop('Person_knows_Person', catalog='git', vids=[1, 10],
              direction='in', excluded_vids=[100, 200]);
```

#### Computing two-edge paths over an induced subgraph

For all-roots path computation (rather than neighborhood extraction), filter
both endpoints first and then join edges. In the example `excluded_vertices`
is an application-supplied table containing internal vertex IDs (`vid BIGINT`)
of the same vertex type. The graph is attached as `git`.

```sql
WITH eligible_edges AS (
    SELECT _graphArSrcIndex AS src, _graphArDstIndex AS dst
    FROM git.main.Person_knows_Person e
    WHERE NOT EXISTS (
        SELECT 1 FROM excluded_vertices x WHERE x.vid = e._graphArSrcIndex
    ) AND NOT EXISTS (
        SELECT 1 FROM excluded_vertices x WHERE x.vid = e._graphArDstIndex
    )
)
SELECT a.src AS root, a.dst AS intermediate, b.dst AS target
FROM eligible_edges a
JOIN eligible_edges b ON a.dst = b.src;
```

This produces one row per matching two-edge combination, including parallel
edge combinations.

### shortest_path

#### Signatures
```sql
TABLE shortest_path(BIGINT src_vertex_id, BIGINT dst_vertex_id, VARCHAR edge_table_name);
TABLE shortest_path(BIGINT src_vertex_id, BIGINT dst_vertex_id, VARCHAR graph_path, src VARCHAR, type VARCHAR, dst VARCHAR);
```

#### DESCRIPTION
Returns a table representing the shortest path between two vertices in a GraphAr graph. The result contains two columns: `step_number` (row index) and `_graphArVertexIndex` (vertex ID at that step).

Two signatures are supported:

1. `TABLE shortest_path(BIGINT src_vertex_id, BIGINT dst_vertex_id, VARCHAR edge_table_name)` — uses an edge table name from an attached GraphAr catalog.
2. `TABLE shortest_path(BIGINT src_vertex_id, BIGINT dst_vertex_id, VARCHAR graph_path, src VARCHAR, type VARCHAR, dst VARCHAR)` — uses a YAML schema file path with named parameters `src`, `type`, and `dst` to specify the edge type.

`src` — The source vertex type name. \
`type` — The edge type name. \
`dst` — The destination vertex type name.

The relationship must be directed, with the same source and destination vertex
type, and have both `ordered_by_source` and `ordered_by_dest` adjacency lists.
One shortest path is returned; use `ORDER BY step_number` to read it in path
order. A vertex outside the domain returns no path.

**Limitation:** a missing or unreadable adjacency offset file does not raise an
error, and the result can be empty although a path exists.

#### Examples
```sql
SELECT * FROM shortest_path(0, 23977, 'Person_knows_Person');

SELECT * FROM shortest_path(0, 23977,
    'data/snap-musae-github/graphar/Git.graph.yaml',
    src='Person', type='knows', dst='Person');
```

### graphar_info

```sql
SELECT * FROM graphar_info();
```

Returns one row containing `extension_commit` and `build_timestamp`.
