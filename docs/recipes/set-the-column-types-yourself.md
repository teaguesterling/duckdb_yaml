# Set the column types yourself for nested and uneven YAML

Use this when type detection gives you a struct where you want a map, or a type that changes between files.

## Install

```sql
INSTALL yaml FROM community;
LOAD yaml;
```

## Make the input

```bash
mkdir -p teams
cat > teams/a.yaml <<'YAML'
team: core
limits:
  cpu: 4
  memory_gb: 16
members: [ana, ben]
build: "007"
YAML
cat > teams/b.yaml <<'YAML'
team: data
limits:
  gpu: 1
members: []
build: "012"
YAML
```

## Query

```sql
DESCRIBE SELECT * FROM read_yaml('teams/*.yaml');
SELECT team, limits, limits['cpu'] AS cpu, len(members) AS n, build
FROM read_yaml('teams/*.yaml',
               columns := {team: 'VARCHAR', limits: 'MAP(VARCHAR, INTEGER)',
                           members: 'VARCHAR[]', build: 'VARCHAR'})
ORDER BY team;
```

## Output

```text
┌─────────────┬─────────────────────────────────────────────────────┬──────┬──────┬─────────┬───────┐
│ column_name │                     column_type                     │ null │ key  │ default │ extra │
├─────────────┼─────────────────────────────────────────────────────┼──────┼──────┼─────────┼───────┤
│ team        │ VARCHAR                                             │ YES  │ NULL │ NULL    │ NULL  │
│ limits      │ STRUCT(cpu TINYINT, memory_gb TINYINT, gpu TINYINT) │ YES  │ NULL │ NULL    │ NULL  │
│ members     │ VARCHAR[]                                           │ YES  │ NULL │ NULL    │ NULL  │
│ build       │ VARCHAR                                             │ YES  │ NULL │ NULL    │ NULL  │
└─────────────┴─────────────────────────────────────────────────────┴──────┴──────┴─────────┴───────┘
┌──────┬───────────────────────┬──────┬───┬───────┐
│ team │        limits         │ cpu  │ n │ build │
├──────┼───────────────────────┼──────┼───┼───────┤
│ core │ {cpu=4, memory_gb=16} │ 4    │ 2 │ 007   │
│ data │ {gpu=1}               │ NULL │ 0 │ 012   │
└──────┴───────────────────────┴──────┴───┴───────┘
```

## Notes and limits

- A `MAP` suits a mapping whose keys differ between files. A `STRUCT` suits fixed keys.
- `DESCRIBE` shows the detected types first, so you can copy them and change only what is wrong.
- `columns` sets the type of each key that you name. A key that you do not name is still returned, with its detected type.

Combines with: None.

Tested on DuckDB 2.0.1, yaml 1.12.3 (community build).
