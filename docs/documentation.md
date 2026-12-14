# Online Retail Store Management System — Technical Documentation

## Part A: System Design Document

### 1. System Overview & Objectives

The **Online Retail Store Management System** is a multi-tier client-server application engineered in C on Linux. Rather than relying on monolithic web scripts, the backend decouples HTTP request handling from persistent state management using **Inter-Process Communication (IPC)**, **System V Semaphores**, **POSIX Threads (`pthreads`)**, **POSIX Signal Handling (`sigaction`)**, and **lock-synchronized low-level file I/O (`flock`)**, backed by a relational **MySQL** database.

### 2. Four-Tier System Architecture

```text
+-----------------------+         HTTP POST         +------------------------------+
|   Web Browser UI      |  -----------------------> | Apache2 Web Server           |
| (HTML5 / CSS / JS)    |  <----------------------- | /var/www/html/index.html     |
+-----------------------+         text/plain        +--------------+---------------+
                                                                   | fork() / exec()
                                                                   v
+-----------------------+    /tmp/retail_req.fifo   +------------------------------+
| Persistent Backend    |  <----------------------- | CGI Gateway (store.cgi)      |
| Daemon                |  -----------------------> | /usr/lib/cgi-bin/store.cgi   |
| (./store_daemon)      |  /tmp/retail_res_PID.fifo +------------------------------+
+---+-------+-------+---+
    |       |       |
    |       |       +---> [pthread Worker] Auto-advances order status every 20s
    |       +-----------> [SysV Semaphore] Mutual exclusion on inventory & checkout
    |       +-----------> [Low-Level I/O] open()/write()/flock() -> /tmp/retail_audit.log
    v
+-----------------------+
| MySQL Database        | Tables: users, products, orders, order_items, payments
| (retail_db)           | ACID transactions (START TRANSACTION / COMMIT / ROLLBACK)
+-----------------------+
```

### 3. Linux Systems Programming Primitives

| Concept | Linux System Calls / APIs | Role in the System |
| --- | --- | --- |
| **Inter-Process Communication** | `mkfifo()`, `open()`, `read()`, `write()`, `unlink()` | `store.cgi` sends pipe-delimited requests to `/tmp/retail_req.fifo` and receives responses on a per-process `/tmp/retail_res_<pid>.fifo`. |
| **Process Synchronization** | `semget()`, `semop()`, `semctl()` | Binary System V semaphore (key `0x5245544c`, `SEM_UNDO`) serializes inventory updates and order checkouts to prevent race conditions and overselling. |
| **Multithreading** | `pthread_create()`, `pthread_join()`, `pthread_mutex_lock()` | Background `order_worker` thread polls every 20 seconds and transitions active orders (`Placed` → `Packed` → `Shipped` → `Delivered`). |
| **Signal Handling** | `sigaction()` (`SIGINT`, `SIGTERM`), `signal(SIGPIPE, SIG_IGN)` | Catches termination signals to join the worker thread, unlink `/tmp/retail_req.fifo`, remove the semaphore (`IPC_RMID`), and close MySQL cleanly. |
| **Low-Level File I/O** | `open()`, `write()`, `flock(LOCK_EX)`, `close()` | Appends timestamped authentication, inventory, and payment audit events to `/tmp/retail_audit.log` safely across threads. |
| **Cryptography** | OpenSSL `EVP_DigestInit_ex()` (`SHA-256`) | Hashes user passwords before database comparison or insertion so plaintext passwords are never stored. |

### 4. IPC Message Protocol

Requests are transmitted as newline-terminated strings formatted as `<reply_fifo_path>|<COMMAND>|<ARG1>|...`:

| Command | Request Payload | Success Response |
| --- | --- | --- |
| **Authenticate** | `LOGIN\|username\|password` | `OK\|role\|user_id` |
| **Register** | `REG\|username\|password` | `OK\|Account registered. Please log in.` |
| **Fetch Catalog** | `LIST_PROD` | `OK\|id,name,category,price,stock;...` |
| **Add Product** | `ADD_PROD\|name\|category\|price\|stock` | `OK\|Product added` |
| **Update Product** | `UPD_PROD\|id\|price\|stock` | `OK\|Product updated` |
| **Delete Product** | `DEL_PROD\|id` | `OK\|Product deleted` |
| **Checkout & Pay** | `ORDER\|user_id\|prod_id\|qty\|method` | `OK\|order_id\|TXN_ref\|total` |
| **Order History** | `GET_ORDERS\|role\|user_id` | `OK\|oid,user,prod,qty,total,status,txn;...` |
| **Update Status** | `UPD_ORDER\|order_id\|new_status` | `OK\|Order status updated` |
| **Customer List** | `LIST_CUST` | `OK\|id,username,order_count,total_spend;...` |
| **Sales Analytics** | `REPORT` | `OK\|revenue\|orders\|low_stock\|customers` |

### 5. Relational Database Schema (`retail_db`)

- `users`: `id` (PK, Auto-Increment), `username` (Unique), `password_hash` (CHAR 64, SHA-256), `role` (`ENUM('admin','customer')`), `created_at`.
- `products`: `id` (PK), `name`, `category`, `price` (`DECIMAL(10,2)`), `stock` (`INT CHECK (stock >= 0)`).
- `orders`: `id` (PK), `user_id` (FK → `users.id`), `total_amount` (`DECIMAL(10,2)`), `status` (`ENUM('Placed','Packed','Shipped','Delivered')`), `created_at`.
- `order_items`: `id` (PK), `order_id` (FK → `orders.id`), `product_id` (FK → `products.id`), `quantity`, `unit_price`.
- `payments`: `id` (PK), `order_id` (FK → `orders.id`), `transaction_ref` (Unique), `payment_method`, `status` (`ENUM('Success','Failed')`), `paid_at`.
