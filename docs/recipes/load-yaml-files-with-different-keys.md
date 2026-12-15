# Load a folder of YAML files that do not have the same keys

Use this to compare service definitions or other configuration files.

## Install

```sql
INSTALL yaml FROM community;
LOAD yaml;
```

## Make the input

```bash
mkdir -p services
cat > services/api.yaml <<'YAML'
name: api
replicas: 3
ports:
  - port: 80
  - port: 443
    tls: true
labels:
  team: core
YAML
cat > services/worker.yaml <<'YAML'
name: worker
replicas: 1
ports: []
labels:
  team: data
  tier: batch
YAML
```

## Query

```sql
SELECT * FROM read_yaml('services/*.yaml') ORDER BY name;
SELECT name, p.port, coalesce(p.tls, false) AS tls
FROM (SELECT name, unnest(ports) AS p FROM read_yaml('services/*.yaml'))
ORDER BY name, p.port;
```

## Output

```text
┌────────┬──────────┬─────────────────────────────────────────────────────────┬───────────────────────────────┐
│  name  │ replicas │                          ports                          │            labels             │
├────────┼──────────┼─────────────────────────────────────────────────────────┼───────────────────────────────┤
│ api    │ 3        │ [{'port': 80, 'tls': NULL}, {'port': 443, 'tls': true}] │ {'team': core, 'tier': NULL}  │
│ worker │ 1        │ []                                                      │ {'team': data, 'tier': batch} │
└────────┴──────────┴─────────────────────────────────────────────────────────┴───────────────────────────────┘
┌──────┬──────┬───────┐
│ name │ port │  tls  │
├──────┼──────┼───────┤
│ api  │ 80   │ false │
│ api  │ 443  │ true  │
└──────┴──────┴───────┘
```

## Notes and limits

- Keys that only one file has become `NULL` in the other rows.
- `unnest` drops a row whose list is empty. `worker` has no ports, so the second result does not show it.

Combines with: None.

Tested on DuckDB 2.0.1, yaml 1.12.3 (community build).
