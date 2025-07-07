#!/usr/bin/env python3
import time
import subprocess
import os
import threading
from queue import Queue
import statistics

class ConcurrentTester:
    def __init__(self):
        self.client_path = "rmdb_client/build/rmdb_client"
        self.output_file = "concurrency_test_results.txt"
        self.lock = threading.Lock()
        self.test_cases = []
        
    def generate_test_files(self):
        """生成并发测试SQL文件"""
        # 基础表结构
        with open("setup.sql", 'w') as f:
            f.write("CREATE TABLE account(id INT, balance FLOAT);\n")
            f.write("INSERT INTO account VALUES (1, 1000.00);\n")
            f.write("INSERT INTO account VALUES (2, 2000.00);\n")
            f.write("INSERT INTO account VALUES (3, 3000.00);\n")
        
        # 定义5种并发测试场景
        test_scenarios = [
            ("单表并发更新", 
             ["BEGIN; UPDATE account SET balance=balance+100 WHERE id=1; COMMIT;",
              "BEGIN; UPDATE account SET balance=balance-50 WHERE id=1; COMMIT;"]),
              
            ("跨表死锁场景",
             ["BEGIN; UPDATE account SET balance=900 WHERE id=1; UPDATE account SET balance=2100 WHERE id=2; COMMIT;",
              "BEGIN; UPDATE account SET balance=1900 WHERE id=2; UPDATE account SET balance=1100 WHERE id=1; COMMIT;"]),
              
            ("高并发插入",
             ["BEGIN; INSERT INTO account VALUES (4, 4000.00); COMMIT;",
              "BEGIN; INSERT INTO account VALUES (5, 5000.00); COMMIT;"]),
              
            ("混合读写负载",
             ["BEGIN; SELECT * FROM account WHERE id=1; UPDATE account SET balance=balance+100 WHERE id=2; COMMIT;",
              "BEGIN; SELECT * FROM account WHERE id=2; UPDATE account SET balance=balance-50 WHERE id=3; COMMIT;"]),
              
            ("长时间事务",
             ["BEGIN; SELECT pg_sleep(1); UPDATE account SET balance=balance+200 WHERE id=1; COMMIT;",
              "BEGIN; SELECT pg_sleep(1); UPDATE account SET balance=balance-100 WHERE id=2; COMMIT;"])
        ]
        
        for i, (name, queries) in enumerate(test_scenarios, 1):
            with open(f"test_case_{i}.sql", 'w') as f:
                f.write("\n".join(queries))
            self.test_cases.append((name, f"test_case_{i}.sql"))
        
        # 清理脚本
        with open("cleanup.sql", 'w') as f:
            f.write("DROP TABLE account;\n")

    def run_concurrent_workers(self, sql_file, worker_count=5, duration=10):
        """运行并发工作负载"""
        results = []
        queue = Queue()
        stop_event = threading.Event()
        
        def worker():
            while not stop_event.is_set():
                start_time = time.time()
                try:
                    with open(sql_file) as f:
                        sql = f.read()
                    result = subprocess.run(
                        [self.client_path],
                        input=sql,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                        timeout=5
                    )
                    queue.put((time.time() - start_time, result.stderr == ""))
                except Exception as e:
                    queue.put((0, False))
        
        # 启动工作线程
        threads = []
        for _ in range(worker_count):
            t = threading.Thread(target=worker)
            t.start()
            threads.append(t)
        
        # 运行指定时长
        time.sleep(duration)
        stop_event.set()
        
        # 收集结果
        while not queue.empty():
            results.append(queue.get())
        
        # 计算指标
        latencies = [r[0] for r in results if r[0] > 0]
        success_rate = sum(1 for r in results if r[1]) / len(results) if results else 0
        
        return {
            'throughput': len(results) / duration,
            'avg_latency': statistics.mean(latencies) if latencies else 0,
            'success_rate': success_rate,
            'total_ops': len(results)
        }

    def execute_test_sequence(self):
        """执行完整的测试序列"""
        if not os.path.exists(self.client_path):
            print(f"错误: 客户端程序不存在 - {self.client_path}")
            exit(1)
        
        # 初始化环境
        if os.path.exists(self.output_file):
            os.remove(self.output_file)
        
        # 生成测试文件
        self.generate_test_files()
        
        # 执行初始化
        self.run_sql_file("setup.sql", "环境初始化")
        
        # 运行所有测试用例
        test_results = []
        for name, sql_file in self.test_cases:
            print(f"\n=== 开始测试: {name} ===")
            
            # 预热
            self.run_sql_file(sql_file, f"{name} - 预热", workers=1)
            
            # 正式测试
            metrics = self.run_concurrent_workers(sql_file)
            test_results.append((name, metrics))
            
            # 记录结果
            with open(self.output_file, 'a') as f:
                f.write(f"\n=== {name} ===\n")
                f.write(f"吞吐量: {metrics['throughput']:.2f} ops/s\n")
                f.write(f"平均延迟: {metrics['avg_latency']:.4f} s\n")
                f.write(f"成功率: {metrics['success_rate']:.2%}\n")
                f.write(f"总操作数: {metrics['total_ops']}\n")
            
            print(f"测试完成: 吞吐量={metrics['throughput']:.2f} ops/s, 延迟={metrics['avg_latency']:.4f}s")
        
        # 清理环境
        self.run_sql_file("cleanup.sql", "清理环境")
        
        # 输出汇总报告
        print("\n=== 测试结果汇总 ===")
        for name, metrics in test_results:
            print(f"{name}:")
            print(f"  吞吐量: {metrics['throughput']:.2f} ops/s")
            print(f"  平均延迟: {metrics['avg_latency']:.4f} s")
            print(f"  成功率: {metrics['success_rate']:.2%}")
        
        return test_results

    def run_sql_file(self, sql_file, stage_name, workers=1):
        """执行SQL文件"""
        print(f"执行阶段: {stage_name}")
        try:
            with open(sql_file) as f:
                sql = f.read()
            
            if workers == 1:
                result = subprocess.run(
                    [self.client_path],
                    input=sql,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True
                )
                with self.lock:
                    with open(self.output_file, 'a') as f:
                        f.write(f"\n=== {stage_name} ===\n")
                        f.write(result.stdout)
                        if result.stderr:
                            f.write("\n错误:\n" + result.stderr)
            else:
                threads = []
                for _ in range(workers):
                    t = threading.Thread(
                        target=subprocess.run,
                        args=([self.client_path],),
                        kwargs={'input': sql, 'stdout': subprocess.PIPE, 'stderr': subprocess.PIPE, 'text': True}
                    )
                    threads.append(t)
                    t.start()
                
                for t in threads:
                    t.join()
            
            print(f"阶段完成: {stage_name}")
        except Exception as e:
            print(f"执行出错: {stage_name} - {str(e)}")

if __name__ == "__main__":
    tester = ConcurrentTester()
    results = tester.execute_test_sequence()
    