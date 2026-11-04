# 1. Сборка (§5.1)
make

# 2. Проверка Issue #3 (2b): ошибка подключения при выключенном сервере
./client 127.0.0.1 5000 status T12-1
echo "Exit code: $?"
# Ожидается в stderr: client: cannot connect to 127.0.0.1:5000
# Ожидается Exit code: 3

# 3. Запуск сервера и проверка Issue #2 (2a) и Issue #4 (2c)
./server 5000 &
./client 127.0.0.1 5000 submit "echo hello" 10
# Выведет: T12-1 (Exit code: 0)

./client 127.0.0.1 5000 status T12-1
# Выведет: T12-1 DONE 0 (Exit code: 0)

./client 127.0.0.1 5000 fetch T12-1
# Выведет: hello (Exit code: 0)

./client 127.0.0.1 5000 status T12-99999
echo "Exit code: $?"
# Выведет: T12-99999 UNKNOWN
# Ожидается Exit code: 2

# 4. Проверка Issue #5 (2d): обрыв клиента на полуслове без '\n'
printf "CLIENT SUBMIT 10 0 echo broken" | nc -N 127.0.0.1 5000
# Сервер выведет: "server: client died mid-request, dropping frame" и не упадет