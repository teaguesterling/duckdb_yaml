# Query the CI workflow files of several repositories

Use this to find which jobs run on which runner, or which actions you use, across repositories.

## Install

```sql
INSTALL yaml FROM community;
LOAD yaml;
INSTALL duck_tails FROM community;
LOAD duck_tails;
```

## Make the input

```bash
for r in app lib; do
  git init -q -b main $r
  mkdir -p $r/.github/workflows
done
cat > app/.github/workflows/ci.yml <<'YAML'
name: ci
on: [push]
jobs:
  test:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - run: make test
  deploy:
    runs-on: self-hosted
    steps:
      - uses: actions/checkout@v4
YAML
cat > lib/.github/workflows/ci.yml <<'YAML'
name: ci
on: [push]
jobs:
  test:
    runs-on: ubuntu-22.04
    steps:
      - uses: actions/checkout@v3
      - uses: actions/setup-python@v5
YAML
for r in app lib; do
  git -C $r add -A
  git -C $r -c user.name=Example -c user.email=dev@example.com commit -qm ci
done
```

## Query

```sql
CREATE TABLE jobs AS
WITH files AS (
  SELECT regexp_extract(filename, '([^/]+)/\.github/', 1) AS repo, content
  FROM read_text(['git://app/.github/workflows/*.yml@HEAD',
                  'git://lib/.github/workflows/*.yml@HEAD'])
),
parsed AS (
  SELECT repo, from_yaml(content, {jobs: map {'': {'runs-on': 'VARCHAR',
                                                   steps: [{uses: 'VARCHAR'}]}}}) AS w
  FROM files
),
entries AS (SELECT repo, unnest(map_entries(w.jobs)) AS e FROM parsed)
SELECT repo, e.key AS job, e.value['runs-on'] AS runs_on, e.value.steps AS steps
FROM entries;

SELECT repo, job, runs_on FROM jobs ORDER BY repo, job;

SELECT step.uses AS action, count(*) AS uses, list(DISTINCT repo ORDER BY repo) AS repos
FROM (SELECT repo, unnest(steps) AS step FROM jobs)
WHERE step.uses IS NOT NULL
GROUP BY ALL
ORDER BY action;
```

## Output

```text
┌──────┬────────┬───────────────┐
│ repo │  job   │    runs_on    │
├──────┼────────┼───────────────┤
│ app  │ deploy │ self-hosted   │
│ app  │ test   │ ubuntu-latest │
│ lib  │ test   │ ubuntu-22.04  │
└──────┴────────┴───────────────┘
┌─────────────────────────┬──────┬───────┐
│         action          │ uses │ repos │
├─────────────────────────┼──────┼───────┤
│ actions/checkout@v3     │ 1    │ [lib] │
│ actions/checkout@v4     │ 2    │ [app] │
│ actions/setup-python@v5 │ 1    │ [lib] │
└─────────────────────────┴──────┴───────┘
```

## Notes and limits

- `duck_tails` reads the files as committed at `HEAD`. Edits that you did not commit are not read.
- `read_text` returns a `filename`, so each row keeps its repository. `read_yaml` has no `filename` option.
- The `map {'': ...}` in the structure means: a mapping with any keys, where each value has this shape.
- `yaml_each` accepts only a constant, so this page uses `from_yaml` and `unnest` on a column.
- A `runs-on` that is a list, such as `[self-hosted, linux]`, stays as text in this query.

Combines with: `duck_tails`, which provides the `git://` paths.

Tested on DuckDB 2.0.1, yaml 1.12.3, duck_tails 1.9.0 (community builds).
