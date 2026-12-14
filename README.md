# Online Retail Store Management System (Linux Systems Programming)

An online retail store management system built using **C**, **Linux Systems Programming primitives**, **Apache CGI**, and **MySQL**.

## Linux Systems Programming Features
- **IPC (Named Pipes / FIFOs):** `store.cgi` communicates with the persistent `store_daemon` via `/tmp/retail_req.fifo` and per-request `/tmp/retail_res_<pid>.fifo` pipes.
- **Synchronization:** System V Semaphores (`semget`/`semop`) prevent race conditions during concurrent inventory updates and checkouts.
- **Multithreading (`pthreads`):** A background worker thread automatically advances order statuses (`Placed` -> `Packed` -> `Shipped` -> `Delivered`).
- **Signal Handling (`sigaction`):** Graceful cleanup of FIFOs, semaphores, and MySQL connections on `SIGINT`/`SIGTERM`.
- **Low-Level File I/O (`flock`):** Lock-synchronized audit logging to `/tmp/retail_audit.log`.

## Project Files
- `schema.sql` — MySQL database schema (`retail_db`) and initial seed data
- `store_daemon.c` — Persistent C backend daemon handling IPC, semaphores, worker threads, and MySQL transactions
- `store.cgi.c` — Apache CGI gateway forwarding HTTP POST requests over FIFOs
- `index.html` — Single-page Admin and Customer web interface

## Build & Run

    sudo mysql < schema.sql
    sudo mysql -e "CREATE USER IF NOT EXISTS 'retail_user'@'localhost' IDENTIFIED BY 'retail_pass'; GRANT ALL PRIVILEGES ON retail_db.* TO 'retail_user'@'localhost'; FLUSH PRIVILEGES;"
    gcc -Wall -Wextra store_daemon.c -o store_daemon $(mysql_config --cflags --libs) -lssl -lcrypto -lpthread
    sudo gcc -Wall -Wextra store.cgi.c -o /usr/lib/cgi-bin/store.cgi
    sudo chmod 755 /usr/lib/cgi-bin/store.cgi
    sudo cp index.html /var/www/html/index.html
    ./store_daemon