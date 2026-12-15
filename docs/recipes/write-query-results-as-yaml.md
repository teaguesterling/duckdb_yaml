# Write a query result as YAML

Use this to generate configuration files or readable fixtures from a table.

## Install

```sql
INSTALL yaml FROM community;
LOAD yaml;
```

## Make the input

No files. The query creates its own data.

## Query

```sql
CREATE TABLE services AS
SELECT * FROM (VALUES ('api', 3, [80, 443]), ('worker', 1, [])) t(name, replicas, ports);
COPY services TO 'services.yaml' (FORMAT yaml);
COPY services TO 'flow.yaml' (FORMAT yaml, STYLE flow);
.mode list
.headers off
SELECT content FROM read_text('services.yaml');
SELECT content FROM read_text('flow.yaml');
.mode box
.headers on
SELECT to_yaml(services) AS one_row FROM services WHERE name = 'api';
SELECT * FROM read_yaml('services.yaml') ORDER BY name;
```

## Output

```text
name: api
replicas: 3
ports:
  - 80
  - 443
---
name: worker
replicas: 1
ports:
  []

{name: api, replicas: 3, ports: [80, 443]}
{name: worker, replicas: 1, ports: []}

┌────────────────────────────────────────────┐
│                  one_row                   │
├────────────────────────────────────────────┤
│ {name: api, replicas: 3, ports: [80, 443]} │
└────────────────────────────────────────────┘
┌────────┬──────────┬───────────┐
│  name  │ replicas │   ports   │
├────────┼──────────┼───────────┤
│ api    │ 3        │ [80, 443] │
│ worker │ 1        │ []        │
└────────┴──────────┴───────────┘
```

## Notes and limits

- Each row becomes one YAML document. Documents are separated by `---`.
- The default style is block. `STYLE flow` writes each row on one line.
- `read_yaml` reads the multi-document file back.
- `to_yaml` returns flow style for one value.

Combines with: None.

Tested on DuckDB 2.0.1, yaml 1.12.3 (community build).
