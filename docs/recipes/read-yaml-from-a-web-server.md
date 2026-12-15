# Read YAML files from a web server

Use this when the files are on HTTP or object storage and you do not want to download them first.

## Install

```sql
INSTALL yaml FROM community;
LOAD yaml;
INSTALL httpfs;
LOAD httpfs;
```

## Make the input

```bash
mkdir -p site
printf 'name: api\nreplicas: 3\n' > site/api.yaml
printf 'name: worker\nreplicas: 1\nqueue: jobs\n' > site/worker.yaml
python3 -m http.server 8765 --bind 127.0.0.1 --directory site >server.log 2>&1 &
sleep 1
```

## Query

```sql
SELECT name, replicas, queue
FROM read_yaml(['http://127.0.0.1:8765/api.yaml',
                'http://127.0.0.1:8765/worker.yaml'])
ORDER BY name;
```

## Output

```text
┌────────┬──────────┬───────┐
│  name  │ replicas │ queue │
├────────┼──────────┼───────┤
│ api    │ 3        │ NULL  │
│ worker │ 1        │ jobs  │
└────────┴──────────┴───────┘
```

## Notes and limits

- Give a list of URLs. Plain HTTP has no directory listing, so a glob such as `*.yaml` cannot find files there.
- A key that only one file has is `NULL` for the other files.
- Object storage can list files, so `s3://bucket/path/*.yaml` is the usual form there. That form is not tested on this page.
- Stop the test server with `kill %1` when you are done.

Combines with: `httpfs`, which reads the URLs.

Tested on DuckDB 2.0.1, yaml 1.12.3 (community build).
