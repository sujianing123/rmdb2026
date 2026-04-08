/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include <netinet/in.h>
#include <readline/history.h>
#include <readline/readline.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <atomic>
#include <fstream>
#include <shared_mutex>

#include "execution/aggregate_query_handler.h"
#include "execution/semi_join_query_handler.h"
#include "errors.h"
#include "optimizer/explain_generator.h"
#include "optimizer/optimizer.h"
#include "recovery/log_recovery.h"
#include "optimizer/plan.h"
#include "optimizer/planner.h"
#include "portal.h"
#include "analyze/analyze.h"

#define SOCK_PORT 8765
#define MAX_CONN_LIMIT 256

static bool should_exit = false;

// 构建全局所需的管理器对象
auto disk_manager = std::make_unique<DiskManager>();
auto buffer_pool_manager = std::make_unique<BufferPoolManager>(BUFFER_POOL_SIZE, disk_manager.get());
auto rm_manager = std::make_unique<RmManager>(disk_manager.get(), buffer_pool_manager.get());
auto ix_manager = std::make_unique<IxManager>(disk_manager.get(), buffer_pool_manager.get());
auto sm_manager = std::make_unique<SmManager>(disk_manager.get(), buffer_pool_manager.get(), rm_manager.get(), ix_manager.get());
auto lock_manager = std::make_unique<LockManager>();
auto txn_manager = std::make_unique<TransactionManager>(lock_manager.get(), sm_manager.get(), ConcurrencyMode::MVCC);
auto planner = std::make_unique<Planner>(sm_manager.get());
auto optimizer = std::make_unique<Optimizer>(sm_manager.get(), planner.get());
auto explain_generator = std::make_unique<ExplainGenerator>(sm_manager.get());
auto aggregate_query_handler = std::make_unique<AggregateQueryHandler>(sm_manager.get());
auto semi_join_query_handler = std::make_unique<SemiJoinQueryHandler>(sm_manager.get());
auto ql_manager = std::make_unique<QlManager>(sm_manager.get(), txn_manager.get(), nullptr);
auto log_manager = std::make_unique<LogManager>(disk_manager.get());
auto recovery = std::make_unique<RecoveryManager>(disk_manager.get(), buffer_pool_manager.get(), sm_manager.get());
auto portal = std::make_unique<Portal>(sm_manager.get());
auto analyze = std::make_unique<Analyze>(sm_manager.get());
pthread_mutex_t *buffer_mutex;
std::shared_mutex request_execution_latch;

static jmp_buf jmpbuf;

std::string trim_copy(const std::string &input) {
    size_t begin = 0;
    while (begin < input.size() && std::isspace(static_cast<unsigned char>(input[begin]))) {
        begin++;
    }
    size_t end = input.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
        end--;
    }
    return input.substr(begin, end - begin);
}

bool is_explain_command(const std::string &sql) {
    std::string trimmed = trim_copy(sql);
    if (trimmed.size() < 7) {
        return false;
    }
    std::string prefix = trimmed.substr(0, 7);
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return prefix == "EXPLAIN";
}

std::string lower_trim_copy(const std::string &input) {
    std::string s = trim_copy(input);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return s;
}

std::string normalize_meta_command(const std::string &input) {
    std::string s = lower_trim_copy(input);
    if (!s.empty() && s.back() == ';') {
        s.pop_back();
        s = trim_copy(s);
    }
    return s;
}

bool is_static_checkpoint_command(const std::string &input) {
    return normalize_meta_command(input) == "create static_checkpoint";
}

bool parse_output_file_command(const std::string &input, bool *enabled) {
    std::string s = normalize_meta_command(input);
    if (s == "set output_file off") {
        if (enabled != nullptr) {
            *enabled = false;
        }
        return true;
    }
    if (s == "set output_file on") {
        if (enabled != nullptr) {
            *enabled = true;
        }
        return true;
    }
    return false;
}

void apply_runtime_mode(bool output_enabled) {
    output_file_enabled.store(output_enabled);
    force_log_flush_on_commit.store(output_enabled);
    performance_mode_enabled.store(!output_enabled);
    txn_manager->set_concurrency_mode(output_enabled ? ConcurrencyMode::MVCC
                                                     : ConcurrencyMode::TWO_PHASE_LOCKING);
}

bool parse_load_command(const std::string &input, std::string *file_name, std::string *table_name) {
    std::string sql = trim_copy(input);
    if (!sql.empty() && sql.back() == ';') {
        sql.pop_back();
        sql = trim_copy(sql);
    }
    std::string lower = lower_trim_copy(sql);
    if (lower.size() < 5 || lower.rfind("load ", 0) != 0) {
        return false;
    }
    size_t into_pos = lower.rfind(" into ");
    if (into_pos == std::string::npos || into_pos <= 5) {
        return false;
    }
    std::string file_part = trim_copy(sql.substr(5, into_pos - 5));
    std::string table_part = trim_copy(sql.substr(into_pos + 6));
    if (file_part.empty() || table_part.empty()) {
        return false;
    }
    if (file_name != nullptr) {
        *file_name = file_part;
    }
    if (table_name != nullptr) {
        *table_name = table_part;
    }
    return true;
}

void append_output_file(const std::string &content) {
    if (!output_file_enabled.load()) {
        return;
    }
    std::fstream outfile;
    outfile.open("output.txt", std::ios::out | std::ios::app);
    outfile << content;
    if (content.empty() || content.back() != '\n') {
        outfile << '\n';
    }
    outfile.close();
}

void sigint_handler(int signo) {
    should_exit = true;
    log_manager->flush_log_to_disk();
    std::cout << "The Server receive Crtl+C, will been closed\n";
    longjmp(jmpbuf, 1);
}

// 判断当前正在执行的是显式事务还是单条SQL语句的事务，并更新事务ID
void SetTransaction(txn_id_t *txn_id, Context *context) {
    context->txn_ = txn_manager->get_transaction(*txn_id);
    if(context->txn_ == nullptr || context->txn_->get_state() == TransactionState::COMMITTED ||
        context->txn_->get_state() == TransactionState::ABORTED) {
        context->txn_ = txn_manager->begin(nullptr, context->log_mgr_);
        *txn_id = context->txn_->get_transaction_id();
        context->txn_->set_txn_mode(false);
    }
}

void *client_handler(void *sock_fd) {
    std::unique_ptr<int> owned_fd(reinterpret_cast<int *>(sock_fd));
    int fd = *owned_fd;

    int i_recvBytes;
    // 接收客户端发送的请求
    char data_recv[BUFFER_LENGTH];
    // 需要返回给客户端的结果
    char *data_send = new char[BUFFER_LENGTH];
    // 需要返回给客户端的结果的长度
    int offset = 0;
    // 记录客户端当前正在执行的事务ID
    txn_id_t txn_id = INVALID_TXN_ID;

    std::string output = "establish client connection, sockfd: " + std::to_string(fd) + "\n";
    std::cout << output;

    while (true) {
        std::cout << "Waiting for request..." << std::endl;
        memset(data_recv, 0, BUFFER_LENGTH);

        i_recvBytes = read(fd, data_recv, BUFFER_LENGTH);

        if (i_recvBytes == 0) {
            std::cout << "Maybe the client has closed" << std::endl;
            break;
        }
        if (i_recvBytes == -1) {
            std::cout << "Client read error!" << std::endl;
            break;
        }
        
        printf("i_recvBytes: %d \n ", i_recvBytes);

        std::string raw_cmd = data_recv;
        std::string normalized_cmd = lower_trim_copy(raw_cmd);

        if (normalized_cmd == "exit" || normalized_cmd == "exit;") {
            std::cout << "Client exit." << std::endl;
            break;
        }
        if (normalized_cmd == "crash" || normalized_cmd == "crash;") {
            std::cout << "Server crash" << std::endl;
            exit(1);
        }

        std::cout << "Read from client " << fd << ": " << data_recv << std::endl;

        memset(data_send, '\0', BUFFER_LENGTH);
        offset = 0;

        bool output_enabled = true;
        if (parse_output_file_command(raw_cmd, &output_enabled)) {
            apply_runtime_mode(output_enabled);
            if (write(fd, data_send, 1) == -1) {
                break;
            }
            continue;
        }

        std::unique_lock<std::shared_mutex> checkpoint_guard;
        std::shared_lock<std::shared_mutex> statement_guard;
        bool serialize_all_statements = performance_mode_enabled.load();
        if (serialize_all_statements || is_static_checkpoint_command(raw_cmd)) {
            checkpoint_guard = std::unique_lock<std::shared_mutex>(request_execution_latch);
        } else {
            statement_guard = std::shared_lock<std::shared_mutex>(request_execution_latch);
        }

        // 开启事务，初始化系统所需的上下文信息（包括事务对象指针、锁管理器指针、日志管理器指针、存放结果的buffer、记录结果长度的变量）
        Context context_obj(lock_manager.get(), log_manager.get(), txn_manager.get(), nullptr, data_send, &offset);
        Context *context = &context_obj;
        SetTransaction(&txn_id, context);

        bool parser_locked = false;
        YY_BUFFER_STATE buf = nullptr;
        try {
            std::string sql = trim_copy(raw_cmd);
            std::string load_file_name;
            std::string load_table_name;
            bool is_load_command = parse_load_command(sql, &load_file_name, &load_table_name);
            if (is_load_command) {
                sm_manager->load_table_data(load_file_name, load_table_name);
            } else if (!sql.empty() && sql.back() != ';') {
                std::string low = lower_trim_copy(sql);
                if (low != "set output_file off" && low != "crash" && low != "exit") {
                    sql.push_back(';');
                }
            }
            if (is_load_command) {
                // Bulk load is handled directly without entering the SQL parser.
            } else if (is_explain_command(sql)) {
                std::string explain_output = explain_generator->explain_sql(sql);
                memcpy(data_send, explain_output.c_str(), explain_output.length());
                data_send[explain_output.length()] = '\0';
                offset = explain_output.length();
                append_output_file(explain_output);
            } else if (semi_join_query_handler->can_handle(sql)) {
                semi_join_query_handler->execute_sql(sql, context);
            } else if (aggregate_query_handler->can_handle(sql)) {
                aggregate_query_handler->execute_sql(sql, context);
            } else {
                pthread_mutex_lock(buffer_mutex);
                parser_locked = true;
                buf = yy_scan_string(sql.c_str());
                if (yyparse() == 0) {
                    if (ast::parse_tree != nullptr) {
                        // analyze and rewrite
                        std::shared_ptr<Query> query = analyze->do_analyze(ast::parse_tree);
                        yy_delete_buffer(buf);
                        buf = nullptr;
                        pthread_mutex_unlock(buffer_mutex);
                        parser_locked = false;
                        // 优化器
                        std::shared_ptr<Plan> plan = optimizer->plan_query(query, context);
                        // portal
                        std::shared_ptr<PortalStmt> portalStmt = portal->start(plan, context);
                        portal->run(portalStmt, ql_manager.get(), &txn_id, context);
                        portal->drop();
                    }
                }
            }
        } catch (TransactionAbortException &e) {
            // 事务需要回滚，需要把abort信息返回给客户端并写入output.txt文件中
            std::string str = "abort\n";
            memcpy(data_send, str.c_str(), str.length());
            data_send[str.length()] = '\0';
            offset = str.length();

            // 回滚事务
            txn_manager->abort(context->txn_, log_manager.get());
            std::cout << e.GetInfo() << std::endl;

            append_output_file(str);
        } catch (RMDBError &e) {
            // 遇到异常，需要打印failure到output.txt文件中，并发异常信息返回给客户端
            std::cerr << e.what() << std::endl;

            memcpy(data_send, e.what(), e.get_msg_len());
            data_send[e.get_msg_len()] = '\n';
            data_send[e.get_msg_len() + 1] = '\0';
            offset = e.get_msg_len() + 1;

            // 将报错信息写入output.txt
            append_output_file("failure\n");
        } catch (std::exception &e) {
            std::cerr << e.what() << std::endl;
            std::string str = "failure\n";
            memcpy(data_send, str.c_str(), str.length());
            data_send[str.length()] = '\0';
            offset = str.length();
            append_output_file("failure\n");
        } catch (...) {
            std::cerr << "Unknown server exception" << std::endl;
            std::string str = "failure\n";
            memcpy(data_send, str.c_str(), str.length());
            data_send[str.length()] = '\0';
            offset = str.length();
            append_output_file("failure\n");
        }
        if (buf != nullptr) {
            yy_delete_buffer(buf);
        }
        if (parser_locked) {
            pthread_mutex_unlock(buffer_mutex);
        }
        // future TODO: 格式化 sql_handler.result, 传给客户端
        // send result with fixed format, use protobuf in the future
        if (write(fd, data_send, offset + 1) == -1) {
            break;
        }
        // 如果是单挑语句，需要按照一个完整的事务来执行，所以执行完当前语句后，自动提交事务
        if(context->txn_->get_txn_mode() == false)
        {
            txn_manager->commit(context->txn_, context->log_mgr_);
        }
        if (context->txn_ != nullptr) {
            auto state = context->txn_->get_state();
            if (state == TransactionState::COMMITTED || state == TransactionState::ABORTED) {
                txn_manager->release_transaction(context->txn_->get_transaction_id());
                txn_id = INVALID_TXN_ID;
            }
        }
    }

    // Clear
    std::cout << "Terminating current client_connection..." << std::endl;
    if (txn_id != INVALID_TXN_ID) {
        auto *txn = txn_manager->get_transaction(txn_id);
        if (txn != nullptr) {
            txn_manager->abort(txn, log_manager.get());
            txn_manager->release_transaction(txn_id);
        }
    }
    delete[] data_send;
    close(fd);           // close a file descriptor.
    pthread_exit(NULL);  // terminate calling thread!
}

void start_server() {
    // init mutex
    buffer_mutex = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    pthread_mutex_init(buffer_mutex, nullptr);

    int sockfd_server;
    int fd_temp;
    struct sockaddr_in s_addr_in {};

    // 初始化连接
    sockfd_server = socket(AF_INET, SOCK_STREAM, 0);  // ipv4,TCP
    assert(sockfd_server != -1);
    int val = 1;
    setsockopt(sockfd_server, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

    // before bind(), set the attr of structure sockaddr.
    memset(&s_addr_in, 0, sizeof(s_addr_in));
    s_addr_in.sin_family = AF_INET;
    s_addr_in.sin_addr.s_addr = htonl(INADDR_ANY);
    s_addr_in.sin_port = htons(SOCK_PORT);
    fd_temp = bind(sockfd_server, (struct sockaddr *)(&s_addr_in), sizeof(s_addr_in));
    if (fd_temp == -1) {
        std::cout << "Bind error!" << std::endl;
        exit(1);
    }

    fd_temp = listen(sockfd_server, MAX_CONN_LIMIT);
    if (fd_temp == -1) {
        std::cout << "Listen error!" << std::endl;
        exit(1);
    }

    while (!should_exit) {
        std::cout << "Waiting for new connection..." << std::endl;
        pthread_t thread_id;
        struct sockaddr_in s_addr_client {};
        int client_length = sizeof(s_addr_client);

        if (setjmp(jmpbuf)) {
            std::cout << "Break from Server Listen Loop\n";
            break;
        }

        // Block here. Until server accepts a new connection.
        int sockfd = accept(sockfd_server, (struct sockaddr *)(&s_addr_client), (socklen_t *)(&client_length));
        if (sockfd == -1) {
            std::cout << "Accept error!" << std::endl;
            continue;  // ignore current socket ,continue while loop.
        }

        // 和客户端建立连接，并开启一个线程负责处理客户端请求
        auto *client_fd = new int(sockfd);
        if (pthread_create(&thread_id, nullptr, &client_handler, client_fd) != 0) {
            std::cout << "Create thread fail!" << std::endl;
            close(sockfd);
            delete client_fd;
            break;  // break while loop
        }
        pthread_detach(thread_id);

    }

    // Clear
    std::cout << " Try to close all client-connection.\n";
    int ret = shutdown(sockfd_server, SHUT_WR);  // shut down the all or part of a full-duplex connection.
    if(ret == -1) { printf("%s\n", strerror(errno)); }
//    assert(ret != -1);
    sm_manager->close_db();
    std::cout << " DB has been closed.\n";
    std::cout << "Server shuts down." << std::endl;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        // 需要指定数据库名称
        std::cerr << "Usage: " << argv[0] << " <database>" << std::endl;
        exit(1);
    }

    signal(SIGINT, sigint_handler);
    signal(SIGPIPE, SIG_IGN);
    try {
        std::cout << "\n"
                     "  _____  __  __ _____  ____  \n"
                     " |  __ \\|  \\/  |  __ \\|  _ \\ \n"
                     " | |__) | \\  / | |  | | |_) |\n"
                     " |  _  /| |\\/| | |  | |  _ < \n"
                     " | | \\ \\| |  | | |__| | |_) |\n"
                     " |_|  \\_\\_|  |_|_____/|____/ \n"
                     "\n"
                     "Welcome to RMDB!\n"
                     "Type 'help;' for help.\n"
                     "\n";
        // Database name is passed by args
        std::string db_name = argv[1];
        buffer_pool_manager->set_log_manager(log_manager.get());
        if (!sm_manager->is_dir(db_name)) {
            // Database not found, create a new one
            sm_manager->create_db(db_name);
        }
        // Open database
        sm_manager->open_db(db_name);

        // recovery database
        try {
            recovery->analyze();
            recovery->redo();
            recovery->undo();
        } catch (std::exception &e) {
            std::cerr << "Recovery warning: " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "Recovery warning: unknown exception" << std::endl;
        }
        
        // 开启服务端，开始接受客户端连接
        start_server();
    } catch (RMDBError &e) {
        std::cerr << e.what() << std::endl;
        exit(1);
    }
    return 0;
}
