#pragma once
#include <array>
#include <iostream>
#include <string_view>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif
namespace rm::recorder {
// The input is bounded and never included in a diagnostic or process argument.
template<class T> void wipe(T& value) {
    volatile auto* p = value.data();
    for (size_t i=0; i<value.size(); ++i) p[i] = 0;
}
struct Password {
    std::array<char,1026> data{};
    size_t count{};
    Password()=default;
    Password(const Password&)=delete;
    Password& operator=(const Password&)=delete;
    static void require(bool ok,const char* msg) { if (!ok) throw std::invalid_argument(msg); }
    ~Password() { wipe(data); }
    std::string_view view() const { return {data.data(),count}; }
    void read(bool pipe, const char* prompt) {
        constexpr auto error = "could not read password securely (use a terminal or --password-stdin)";
#ifdef _WIN32
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode{};
        const bool console = GetConsoleMode(input,&mode);
        require(console != pipe,error);
        if (!pipe) {
            std::cerr << prompt << std::flush;
            require(SetConsoleMode(input,mode & ~ENABLE_ECHO_INPUT),error);
            std::array<wchar_t,1027> line{};
            DWORD n{};
            const auto ok = ReadConsoleW(input,line.data(),static_cast<DWORD>(line.size()),&n,nullptr);
            const bool restored = SetConsoleMode(input,mode);
            std::cerr << '\n';
            if (!ok || !restored || n == 0 || line[n-1]!=L'\n') {
                wipe(line);
                throw std::runtime_error(error);
            }
            while (n && (line[n-1]==L'\r' || line[n-1]==L'\n')) --n;
            const int bytes = WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,line.data(),
                static_cast<int>(n),data.data(),1024,nullptr,nullptr);
            wipe(line);
            require(bytes>0,error);
            count = static_cast<size_t>(bytes);
        } else
#else
        const bool console = isatty(STDIN_FILENO)==1;
        require(console != pipe,error);
        if (!pipe) {
            termios original{};
            require(tcgetattr(STDIN_FILENO,&original)==0,error);
            auto hidden = original;
            hidden.c_lflag &= ~ECHO;
            std::cerr << prompt << std::flush;
            require(tcsetattr(STDIN_FILENO,TCSAFLUSH,&hidden)==0,error);
            const auto n = ::read(STDIN_FILENO,data.data(),data.size());
            const bool restored = tcsetattr(STDIN_FILENO,TCSAFLUSH,&original)==0;
            std::cerr << '\n';
            require(restored && n>0 && data[n-1]=='\n',error);
            count = static_cast<size_t>(n-1);
        } else
#endif
        {
            char c{};
            while (count<data.size() && std::cin.get(c) && c!='\n') data[count++] = c;
            if (count && data[count-1]=='\r') --count;
        }
        require(count>=12 && count<=1024 && view().find('\0')==std::string_view::npos,
                "use a strong passphrase of 12 to 1024 UTF-8 bytes");
    }
};

}
