CREATE TABLE orders (id INTEGER, amount INTEGER);
CREATE TABLE totals (amount INTEGER);

INSERT INTO totals (amount)
SELECT SUM(amount) FROM orders;
