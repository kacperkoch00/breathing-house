-- An explicit unpair must survive the next reading. Monitors insert unknown
-- sensors as they arrive; this table is the set they must not recreate.
CREATE TABLE IF NOT EXISTS home_api.unpaired_sensor (
  sensor_id TEXT PRIMARY KEY,
  unpaired_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
