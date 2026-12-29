// clang uses the system's thread-local storage and MinGW's libstdc++ its own: std::call_once needs one that agrees.
namespace std
{
    thread_local void *__once_callable = nullptr;
    thread_local void (*__once_call)() = nullptr;
    extern "C" void __once_proxy()
    {
        auto *call = __once_call;
        __once_call = nullptr;
        call();
    }
}
