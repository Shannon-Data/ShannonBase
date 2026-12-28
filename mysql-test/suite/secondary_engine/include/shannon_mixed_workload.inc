# Shared setup for the mixed HTAP workload tests.
#
# One session runs a TPC-C-like OLTP transaction loop (tpcc_run) against the
# primary InnoDB tables while another session runs TPC-H-like analytical
# queries through the Rapid secondary engine.  The TPCC tables are also loaded
# into Rapid, so committed OLTP changes have to propagate (redo apply) while
# the analytical session executes.
#
# The caller is expected to call --source this include with query/result logging
# disabled (or let the include manage it) and to clean up the database with
# DROP DATABASE sh_mixed_workload.
#
# The SQL is a deterministic manual analogue of sysbench/TPC-C so that the case
# does not depend on an external client in MTR:
#   - point SELECT/UPDATE on customer and stock,
#   - INSERT into orders/new_order/order_line/history,
#   - DELETE from new_order,
#   - COMMIT per transaction,
#   - per-transaction latency recorded in tpcc_latency (for P95/P99 checks).

--disable_query_log
--disable_result_log
--disable_warnings

SET use_secondary_engine=OFF;
SET @mixed_saved_cte_depth=@@SESSION.cte_max_recursion_depth;
SET SESSION cte_max_recursion_depth=140000;

DROP DATABASE IF EXISTS sh_mixed_workload;
CREATE DATABASE sh_mixed_workload;
USE sh_mixed_workload;

# TPC-C-like OLTP tables.  They are loaded into Rapid as well as InnoDB so
# that DML produces change-propagation/redo-apply work.
CREATE TABLE warehouse (
  w_id INT PRIMARY KEY,
  w_ytd DECIMAL(12,2) NOT NULL
) SECONDARY_ENGINE=rapid;

CREATE TABLE district (
  d_w_id INT NOT NULL,
  d_id INT NOT NULL,
  d_ytd DECIMAL(12,2) NOT NULL,
  PRIMARY KEY (d_w_id, d_id)
) SECONDARY_ENGINE=rapid;

CREATE TABLE customer (
  c_id INT PRIMARY KEY,
  c_d_id INT NOT NULL,
  c_w_id INT NOT NULL,
  c_balance DECIMAL(12,2) NOT NULL,
  c_ytd_payment DECIMAL(12,2) NOT NULL,
  c_payment_cnt INT NOT NULL
) SECONDARY_ENGINE=rapid;

CREATE TABLE stock (
  s_w_id INT NOT NULL,
  s_i_id INT NOT NULL,
  s_quantity INT NOT NULL,
  s_ytd INT NOT NULL,
  s_order_cnt INT NOT NULL,
  PRIMARY KEY (s_w_id, s_i_id)
) SECONDARY_ENGINE=rapid;

CREATE TABLE orders (
  o_id INT PRIMARY KEY,
  o_w_id INT NOT NULL,
  o_d_id INT NOT NULL,
  o_c_id INT NOT NULL,
  o_carrier_id INT NULL,
  o_ol_cnt INT NOT NULL,
  o_entry_d DATETIME NOT NULL,
  o_local TINYINT NOT NULL
) SECONDARY_ENGINE=rapid;

CREATE TABLE new_order (
  no_o_id INT NOT NULL,
  no_w_id INT NOT NULL,
  no_d_id INT NOT NULL,
  PRIMARY KEY (no_w_id, no_d_id, no_o_id)
) SECONDARY_ENGINE=rapid;

CREATE TABLE order_line (
  ol_o_id INT NOT NULL,
  ol_w_id INT NOT NULL,
  ol_d_id INT NOT NULL,
  ol_number INT NOT NULL,
  ol_i_id INT NOT NULL,
  ol_supply_w_id INT NOT NULL,
  ol_quantity INT NOT NULL,
  ol_amount DECIMAL(12,2) NOT NULL,
  ol_dist_info CHAR(24) NOT NULL,
  PRIMARY KEY (ol_w_id, ol_d_id, ol_o_id, ol_number)
) SECONDARY_ENGINE=rapid;

CREATE TABLE history (
  h_id INT PRIMARY KEY,
  h_c_id INT NOT NULL,
  h_d_id INT NOT NULL,
  h_w_id INT NOT NULL,
  h_amount DECIMAL(12,2) NOT NULL,
  h_date DATETIME NOT NULL
) SECONDARY_ENGINE=rapid;

# TPC-H-like analytical table (lineitem).  Static during the concurrent phase
# so the analytical answer is deterministic while OLTP tables are changing.
CREATE TABLE lineitem (
  l_orderkey INT NOT NULL,
  l_partkey INT NOT NULL,
  l_suppkey INT NOT NULL,
  l_quantity INT NOT NULL,
  l_extendedprice DECIMAL(12,2) NOT NULL,
  l_discount DECIMAL(12,2) NOT NULL,
  l_tax DECIMAL(12,2) NOT NULL,
  l_returnflag CHAR(1) NOT NULL,
  l_linestatus CHAR(1) NOT NULL,
  l_shipdate DATE NOT NULL,
  l_comment CHAR(44) NOT NULL,
  PRIMARY KEY (l_orderkey, l_partkey)
) SECONDARY_ENGINE=rapid;

# Below the 4 * 1024 rows/worker threshold: a same-session query on this table
# must stay serial even when the session ceiling allows parallel workers.
CREATE TABLE lineitem_small (
  l_orderkey INT NOT NULL,
  l_partkey INT NOT NULL,
  l_suppkey INT NOT NULL,
  l_quantity INT NOT NULL,
  l_extendedprice DECIMAL(12,2) NOT NULL,
  l_discount DECIMAL(12,2) NOT NULL,
  l_tax DECIMAL(12,2) NOT NULL,
  l_returnflag CHAR(1) NOT NULL,
  l_linestatus CHAR(1) NOT NULL,
  l_shipdate DATE NOT NULL,
  l_comment CHAR(44) NOT NULL,
  PRIMARY KEY (l_orderkey, l_partkey)
) SECONDARY_ENGINE=rapid;

# Insert-only marker used to measure how long committed DML takes to become
# visible to a forced Rapid reader (redo apply lag).
CREATE TABLE workload_marker (
  id INT PRIMARY KEY,
  committed_at DATETIME(6) NOT NULL
) SECONDARY_ENGINE=rapid;

# Plain InnoDB table recording per-transaction OLTP latency in microseconds.
CREATE TABLE tpcc_latency (
  id INT AUTO_INCREMENT PRIMARY KEY,
  latency_us BIGINT NOT NULL
) ENGINE=InnoDB;

# Seed the TPCC tables with deterministic data.
INSERT INTO warehouse VALUES (1, 0.00);
INSERT INTO district VALUES (1, 1, 0.00), (1, 2, 0.00);
INSERT INTO customer
WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 100)
SELECT n, 1 + (n % 2), 1, 1000.00, 0.00, 0 FROM seq;
INSERT INTO stock
WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 200)
SELECT 1, n, 100, 0, 0 FROM seq;
INSERT INTO orders
WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 300)
SELECT n, 1, 1 + (n % 2), 1 + (n % 100), IF(n % 5 = 0, NULL, 1 + (n % 10)), 3,
       TIMESTAMP('2026-01-01 00:00:00'), 1
FROM seq;
INSERT INTO new_order SELECT o_id, o_w_id, o_d_id FROM orders;
INSERT INTO order_line
WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 900)
SELECT 1 + ((n - 1) DIV 3), 1, 1 + ((1 + ((n - 1) DIV 3)) % 2), 1 + ((n - 1) % 3),
       1 + (n % 200), 1, 1 + (n % 10), (n % 50) * 1.25, 'dist'
FROM seq;
INSERT INTO history VALUES (0, 0, 0, 0, 0.00, TIMESTAMP('2026-01-01 00:00:00'));
INSERT INTO workload_marker VALUES (0, TIMESTAMP('2026-01-01 00:00:00'));

# 70,000 rows: enough for 4 parallel scan windows at 4 * 1024 rows/worker
# (and for 8 workers if a session ceiling requests them).
INSERT INTO lineitem
WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 70000)
SELECT n,
       1 + (n % 2000),
       1 + (n % 100),
       1 + (n % 50),
       1000.00 + (n % 97) * 10.25,
       (n % 10) / 100.00,
       (n % 8) / 100.00,
       ELT(1 + (n % 3), 'N', 'A', 'R'),
       ELT(1 + (n % 2), 'F', 'O'),
       DATE_ADD('1992-01-01', INTERVAL (n % 2557) DAY),
       CONCAT('comment_', LPAD(n, 6, '0'), '_', REPEAT('x', 20))
FROM seq;
INSERT INTO lineitem_small SELECT * FROM lineitem WHERE l_orderkey <= 3000;

ANALYZE TABLE warehouse, district, customer, stock, orders, new_order, order_line,
              history, workload_marker, lineitem, lineitem_small;
ALTER TABLE warehouse SECONDARY_LOAD;
ALTER TABLE district SECONDARY_LOAD;
ALTER TABLE customer SECONDARY_LOAD;
ALTER TABLE stock SECONDARY_LOAD;
ALTER TABLE orders SECONDARY_LOAD;
ALTER TABLE new_order SECONDARY_LOAD;
ALTER TABLE order_line SECONDARY_LOAD;
ALTER TABLE history SECONDARY_LOAD;
ALTER TABLE workload_marker SECONDARY_LOAD;
ALTER TABLE lineitem SECONDARY_LOAD;
ALTER TABLE lineitem_small SECONDARY_LOAD;

# One TPC-C-like transaction per iteration: point SELECT/UPDATE on customer and
# stock, new-order inserts into orders/new_order/order_line/history, and a
# delivery-style delete from new_order.  Each transaction is committed before
# the latency sample is recorded.
DROP PROCEDURE IF EXISTS tpcc_run;
DELIMITER //;
CREATE PROCEDURE tpcc_run(IN iterations INT)
BEGIN
  DECLARE i INT DEFAULT 0;
  DECLARE v_t0 DATETIME(6);
  DECLARE v_t1 DATETIME(6);
  DECLARE v_bal DECIMAL(12,2) DEFAULT 0.00;
  DECLARE v_q INT DEFAULT 0;
  WHILE i < iterations DO
    SET v_t0 = NOW(6);
    START TRANSACTION;
    SELECT c_balance INTO v_bal
      FROM customer WHERE c_id = 1 + ((i * 17) % 100) FOR UPDATE;
    UPDATE customer
       SET c_balance = v_bal - ((i % 13) * 0.01),
           c_ytd_payment = c_ytd_payment + ((i % 13) * 0.01),
           c_payment_cnt = c_payment_cnt + 1
     WHERE c_id = 1 + ((i * 17) % 100);
    SELECT s_quantity INTO v_q
      FROM stock WHERE s_w_id = 1 AND s_i_id = 1 + ((i * 29) % 200) FOR UPDATE;
    UPDATE stock
       SET s_quantity = IF(v_q > 0, v_q - 1, 0),
           s_ytd = s_ytd + 1,
           s_order_cnt = s_order_cnt + 1
     WHERE s_w_id = 1 AND s_i_id = 1 + ((i * 29) % 200);
    INSERT INTO orders(o_id, o_w_id, o_d_id, o_c_id, o_carrier_id, o_ol_cnt, o_entry_d, o_local)
      VALUES (1000 + i, 1, 1 + (i % 2), 1 + ((i * 17) % 100), NULL, 2, NOW(), 1);
    INSERT INTO new_order(no_o_id, no_w_id, no_d_id)
      VALUES (1000 + i, 1, 1 + (i % 2));
    INSERT INTO order_line(ol_o_id, ol_w_id, ol_d_id, ol_number, ol_i_id,
                           ol_supply_w_id, ol_quantity, ol_amount, ol_dist_info)
      VALUES (1000 + i, 1, 1 + (i % 2), 1, 1 + ((i * 29) % 200), 1, 1 + (i % 5),
              (i % 50) * 1.25, 'dist'),
             (1000 + i, 1, 1 + (i % 2), 2, 1 + ((i * 31) % 200), 1, 1 + ((i + 1) % 5),
              (i % 50) * 1.25 + 1.00, 'dist');
    INSERT INTO history(h_id, h_c_id, h_d_id, h_w_id, h_amount, h_date)
      VALUES (1000 + i, 1 + ((i * 17) % 100), 1 + (i % 2), 1, (i % 13) * 0.01, NOW());
    DELETE FROM new_order
     WHERE no_w_id = 1 AND no_d_id = 1 + (i % 2) AND no_o_id = 1 + (i % 300);
    COMMIT;
    SET v_t1 = NOW(6);
    INSERT INTO tpcc_latency(latency_us) VALUES (TIMESTAMPDIFF(MICROSECOND, v_t0, v_t1));
    SET i = i + 1;
  END WHILE;
END//
DELIMITER ;//

# TPC-H Q1-like grouped aggregate used as the OLAP query.
# Kept as a repeated literal in each test so the query under test is visible
# in the test file and in the optimizer trace.

--enable_warnings
--enable_result_log
--enable_query_log
