# Copyright (c) 2026, Shannon Data AI and/or its affiliates.
# Throw at the selected allocation stage, then verify fencing and reload.
CREATE TABLE cb_alloc (id INT PRIMARY KEY,v INT) SECONDARY_ENGINE=rapid;
INSERT INTO cb_alloc VALUES (1,10);
--eval SET GLOBAL debug='+d,$allocation_hook'
ALTER TABLE cb_alloc SECONDARY_LOAD;
if ($checkpoint_dir) {
  # Establish a durable image before injecting the notification failure.
  --source suite/secondary_engine/include/wait_native_checkpoint.inc
}
INSERT INTO cb_alloc VALUES (2,20);
SET use_secondary_engine=FORCED;
--error ER_SECONDARY_ENGINE
SELECT SUM(v) FROM cb_alloc;
SHOW WARNINGS;
SET use_secondary_engine=ON;
SELECT COUNT(*),SUM(v) FROM cb_alloc;
SET use_secondary_engine=OFF;
--let $allocation_fenced = `SELECT COUNT(*) FROM performance_schema.rpd_tables t JOIN performance_schema.rpd_table_id i ON t.ID=i.ID WHERE i.TABLE_NAME='cb_alloc' AND t.STALE_REASON='RPD_PARSING_OOM'`
if ($allocation_fenced != 1) {
  --die Allocation failure must mark the loaded table stale before permitting fallback
}
ALTER TABLE cb_alloc SECONDARY_UNLOAD;
--eval SET GLOBAL debug='-d,$allocation_hook'
ALTER TABLE cb_alloc SECONDARY_LOAD;
INSERT INTO cb_alloc VALUES (3,30);
--let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM cb_alloc
--source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
ALTER TABLE cb_alloc SECONDARY_UNLOAD;
DROP TABLE cb_alloc;
