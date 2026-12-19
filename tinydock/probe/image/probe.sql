CREATE TABLE b (entry_id BYTEA PRIMARY KEY, sequence INTEGER NOT NULL);
CREATE TEMP TABLE commands AS SELECT (n-1)/200 AS part,
  'INSERT INTO b (entry_id, sequence) VALUES ' || string_agg(format('(%L,%s)', decode(md5(n::text), 'hex'), n), ',' ORDER BY n) ||
  ' ON CONFLICT DO NOTHING RETURNING entry_id' AS command
  FROM generate_series(1, 4000) AS n GROUP BY 1;
CREATE TEMP TABLE t (label text, at timestamptz);
INSERT INTO t VALUES ('start', clock_timestamp());
DO $$ DECLARE stmt text; BEGIN FOR stmt IN SELECT command FROM commands ORDER BY part LOOP EXECUTE stmt; END LOOP; END $$;
INSERT INTO t VALUES ('write', clock_timestamp());
DO $$ DECLARE stmt text; BEGIN FOR stmt IN SELECT command FROM commands ORDER BY part LOOP EXECUTE stmt; END LOOP; END $$;
INSERT INTO t VALUES ('retry', clock_timestamp());
SELECT string_agg(label || '=' || round(extract(epoch FROM at - prev) * 1000), ' ') FROM (SELECT label, at, lag(at) OVER (ORDER BY ctid) prev FROM t) x WHERE prev IS NOT NULL;
