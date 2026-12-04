# Copyright (c) 2026, Shannon Data AI and/or its affiliates.
# Exercise each LOAD writer on an already loaded table in both CP modes.
CREATE TABLE load_cp (id INT PRIMARY KEY,v INT) SECONDARY_ENGINE=rapid;
INSERT INTO load_cp VALUES (1,10);
ALTER TABLE load_cp SECONDARY_LOAD;
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD DATA INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load.tsv' INTO TABLE load_cp
--let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM load_cp
--source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD DATA INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load_fixed.txt' INTO TABLE load_cp FIELDS TERMINATED BY '' ENCLOSED BY ''
--let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM load_cp
--source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD XML INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load.xml' INTO TABLE load_cp
--let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM load_cp
--source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
# LOCAL has implicit IGNORE semantics. CAPTURE must fail closed; binlog can
# describe the physical row outcomes and continue propagating them.
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD DATA LOCAL INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load_local.tsv' INTO TABLE load_cp
SET use_secondary_engine=FORCED;
if ($capture) {
  --error ER_SECONDARY_ENGINE
  SELECT SUM(v) FROM load_cp;
}
if (!$capture) {
  --let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM load_cp
  --source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
}
SET use_secondary_engine=OFF;
ALTER TABLE load_cp SECONDARY_UNLOAD;
ALTER TABLE load_cp SECONDARY_LOAD;
# A failure after one successful row must keep InnoDB's statement rollback.
BEGIN;
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--error ER_DUP_ENTRY
--eval LOAD DATA INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load_bad.tsv' INTO TABLE load_cp
COMMIT;
SELECT COUNT(*),SUM(v) FROM load_cp;
SET use_secondary_engine=FORCED;
if ($capture) {
  --error ER_SECONDARY_ENGINE
  SELECT SUM(v) FROM load_cp;
}
if (!$capture) {
  --let $assert_digest = SELECT CONCAT(COUNT(*),':',SUM(v)) FROM load_cp
  --source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
}
SET use_secondary_engine=OFF;
ALTER TABLE load_cp SECONDARY_UNLOAD;
ALTER TABLE load_cp SECONDARY_LOAD;
# REPLACE and IGNORE do not describe an unconditional physical INSERT.
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD DATA INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load.tsv' REPLACE INTO TABLE load_cp SET v=21
SET use_secondary_engine=FORCED;
if ($capture) {
  --error ER_SECONDARY_ENGINE
  SELECT SUM(v) FROM load_cp;
}
if (!$capture) {
  --let $assert_digest = SELECT GROUP_CONCAT(CONCAT(id,':',v) ORDER BY id) FROM load_cp
  --source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
}
SET use_secondary_engine=OFF;
ALTER TABLE load_cp SECONDARY_UNLOAD;
ALTER TABLE load_cp SECONDARY_LOAD;
--disable_warnings
--replace_result $MYSQLTEST_VARDIR MYSQLTEST_VARDIR
--eval LOAD DATA INFILE '$MYSQLTEST_VARDIR/tmp/rapid_load.tsv' IGNORE INTO TABLE load_cp
--enable_warnings
SET use_secondary_engine=FORCED;
if ($capture) {
  --error ER_SECONDARY_ENGINE
  SELECT SUM(v) FROM load_cp;
}
if (!$capture) {
  --let $assert_digest = SELECT GROUP_CONCAT(CONCAT(id,':',v) ORDER BY id) FROM load_cp
  --source suite/secondary_engine/include/assert_rapid_matches_innodb.inc
}
SET use_secondary_engine=OFF;
ALTER TABLE load_cp SECONDARY_UNLOAD;
DROP TABLE load_cp;
