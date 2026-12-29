#include "delegate-mq/DelegateMQ.h"
#include "UnitTestCommon.h"
#include <iostream>
#include <set>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <vector>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>

using namespace dmq;
using namespace dmq::os;
using namespace std;
using namespace UnitTestData;

static Thread workerThread("DelegateAsyncWaitTests");

namespace AsyncWait
{
    struct TestReturn
    {
        ~TestReturn()
        {
            val++;
        }
        static int val;
    };

    int TestReturn::val = 0;

    class TestReturnClass
    {
    public:
        TestReturn Func() { return TestReturn{}; }
    };

    // Target functions/classes used to verify that a target function throwing
    // an exception on the destination thread does not deadlock the source
    // thread's blocking operator() call (regression test for a missing
    // semaphore signal on the exception path in DelegateAsyncWait::Invoke()).
    static void FreeFuncThrows(int)
    {
        throw std::runtime_error("AsyncWait test exception");
    }

    class ThrowingClass
    {
    public:
        void MemberFuncThrows(int) { throw std::runtime_error("AsyncWait test exception"); }
    };
}
using namespace AsyncWait;

static void DelegateFreeAsyncWaitTests()
{
    using Del = DelegateFreeAsyncWait<void(int)>;

    Del delegate1(FreeFuncInt1, workerThread);
    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());
    std::invoke(delegate1, TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    delegate1.SetPriority(Priority::URGENT);
    auto delegate2 = delegate1;
    DMQ_ASSERT_TRUE(delegate1 == delegate2);
    DMQ_ASSERT_TRUE(delegate2.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate1.Empty());
    DMQ_ASSERT_TRUE(!delegate2.Empty());

    Del delegate3(FreeFuncInt1, workerThread);
    delegate3 = delegate1;
    DMQ_ASSERT_TRUE(delegate3 == delegate1);
    DMQ_ASSERT_TRUE(delegate3);

    delegate3.Clear();
    DMQ_ASSERT_TRUE(delegate3.Empty());
    DMQ_ASSERT_TRUE(!delegate3);

    auto* delegate4 = delegate1.Clone();
    DMQ_ASSERT_TRUE(*delegate4 == delegate1);
    delete delegate4;

    auto delegate5 = std::move(delegate1);
    DMQ_ASSERT_TRUE(delegate5.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate5.Empty());
    DMQ_ASSERT_TRUE(delegate1.Empty());

    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(!delegate1.IsSuccess());
    auto rv = delegate1.AsyncInvoke(TEST_INT);
    DMQ_ASSERT_TRUE(!rv.has_value());

    Del delegate6(FreeFuncInt1, workerThread);
    delegate6 = std::move(delegate2);
    DMQ_ASSERT_TRUE(!delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate2.Empty());
    DMQ_ASSERT_TRUE(delegate6 != nullptr);
    DMQ_ASSERT_TRUE(nullptr != delegate6);
    DMQ_ASSERT_TRUE(delegate2 == nullptr);
    DMQ_ASSERT_TRUE(nullptr == delegate2);

    // Compare disparate delegate types
    DelegateFunction<void(int)> other;
    DMQ_ASSERT_TRUE(!(delegate6.Equal(other)));

    delegate6 = nullptr;
    DMQ_ASSERT_TRUE(delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate6 == nullptr);

    Del delegate7(FreeFuncInt1, workerThread, std::chrono::milliseconds(0));
    auto success = delegate7.AsyncInvoke(TEST_INT);
    //DMQ_ASSERT_TRUE(!success.has_value());

    DelegateFreeAsyncWait<std::uint16_t(void)> d;
    DMQ_ASSERT_TRUE(!d);
    auto r = d();
    using ArgT = decltype(r);
#ifndef USE_ALLOCATOR
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
#endif
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::max)() == 0xffff);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_signed == false);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_exact == true);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_integer == true);
    DMQ_ASSERT_TRUE(r == 0);

    // Make sure we get a default constructed return value.
    TestReturn::val = 0;
    DelegateFreeAsyncWait<TestReturn()> testRet;
    DMQ_ASSERT_TRUE(TestReturn::val == 0);
    testRet();
    DMQ_ASSERT_TRUE(TestReturn::val == 1);

#if 0  // AsyncWait cannot return a unique_ptr
    DelegateFreeAsyncWait<std::unique_ptr<int>(int)> delUnique;
    auto tmp = delUnique(10);
    DMQ_ASSERT_TRUE(tmp == nullptr);
    delUnique.Bind(&FuncUnique, workerThread);
    std::unique_ptr<int> up = delUnique(12);
    DMQ_ASSERT_TRUE(*up == 12);
#endif

    auto delS1 = MakeDelegate(FreeFuncInt1, workerThread, WAIT_INFINITE);
    auto delS2 = MakeDelegate(FreeFuncInt1_2, workerThread, WAIT_INFINITE);
    DMQ_ASSERT_TRUE(!(delS1 == delS2));

    std::set<Del> setDel;
    setDel.insert(delS1);
    setDel.insert(delS2);
    DMQ_ASSERT_TRUE(setDel.size() == 2);

    delS1.Clear();
    DMQ_ASSERT_TRUE(delS1.Empty());
    std::swap(delS1, delS2);
    DMQ_ASSERT_TRUE(!delS1.Empty());
    DMQ_ASSERT_TRUE(delS2.Empty());

    std::function<int(int)> stdFunc = MakeDelegate(&FreeFuncIntWithReturn1, workerThread, WAIT_INFINITE);
    int stdFuncRetVal = stdFunc(TEST_INT);
    DMQ_ASSERT_TRUE(stdFuncRetVal == TEST_INT);

#if 0
    // ClassSingleton private constructor. Can't sent singleton as ref (&),
    // pointer (*), or pointer-to-pointer (**) since async delegate makes 
    // copy of ClassSingleton argument.
    auto& singleton = ClassSingleton::GetInstance();
    auto delRef = MakeDelegate(&SetClassSingletonRef, workerThread, WAIT_INFINITE);
    auto delPtr = MakeDelegate(&SetClassSingletonPtr, workerThread, WAIT_INFINITE);
    auto delPtrPtr = MakeDelegate(&SetClassSingletonPtrPtr, workerThread, WAIT_INFINITE);
#endif

    // Shared pointer does not copy singleton object; no copy of shared_ptr arg.
    auto singletonSp = ClassSingleton::GetInstanceSp();
    auto delShared = MakeDelegate(&SetClassSingletonShared, workerThread, WAIT_INFINITE);
    delShared(singletonSp);

    // Test outgoing ptr argument
    StructParam sparam;
    int iparam = 100;
    sparam.val = TEST_INT;
    auto outgoingArg = MakeDelegate(&OutgoingPtrArg, workerThread, WAIT_INFINITE);
    outgoingArg(&sparam, &iparam);
    DMQ_ASSERT_TRUE(sparam.val == TEST_INT + 1);
    DMQ_ASSERT_TRUE(iparam == 101);

    // Test outgoing ptr-ptr argument
    StructParam* psparam = nullptr;
    auto outgoingArg2 = MakeDelegate(&OutgoingPtrPtrArg, workerThread, WAIT_INFINITE);
    outgoingArg2(&psparam);
    DMQ_ASSERT_TRUE(psparam->val == TEST_INT);
    delete psparam;

    // Test outgoing ref argument
    sparam.val = TEST_INT;
    auto outgoingArg3 = MakeDelegate(&OutgoingRefArg, workerThread, WAIT_INFINITE);
    outgoingArg3(sparam);
    DMQ_ASSERT_TRUE(sparam.val == TEST_INT + 1);

    // AsyncWait invoke does not copy Class object when passed to func
    Class classInstance;
    Class::m_construtorCnt = 0;
    auto cntDel = MakeDelegate(&ConstructorCnt, workerThread, WAIT_INFINITE);
    cntDel(&classInstance);
    DMQ_ASSERT_TRUE(Class::m_construtorCnt == 0);

    // Test void* args
    const char* str = "Hello World!";
    void* voidPtr = (void*)str;
    auto voidPtrNotNullDel = MakeDelegate(&VoidPtrArgNotNull, workerThread, WAIT_INFINITE);
    voidPtrNotNullDel(voidPtr);
    auto voidPtrNullDel = MakeDelegate(&VoidPtrArgNull, workerThread, WAIT_INFINITE);
    voidPtrNullDel(nullptr);

    // Test void* return
    auto retVoidPtrDel = MakeDelegate(&RetVoidPtr, workerThread, WAIT_INFINITE);
    auto retVoidPtr = retVoidPtrDel();
    DMQ_ASSERT_TRUE(retVoidPtr != nullptr);
    const char* retStr = (const char*)retVoidPtr;
    DMQ_ASSERT_TRUE(strcmp(retStr, "Hello World!") == 0);

#if 0
    // Invalid: Can't pass a && argument through a message queue
    // Test rvalue ref
    auto rvalueRefDel = MakeDelegate(&FuncRvalueRef, workerThread, WAIT_INFINITE);
    int rv = TEST_INT;
    rvalueRefDel(std::move(rv));
    rvalueRefDel(12345678);
#endif

    // std::string is deep-copied to the heap by the async dispatch mechanism.
    // AsyncWait blocks until the worker executes the function, so we can verify
    // the value actually arrived on the other thread.
    {
        std::string received;
        std::function<void(const std::string&)> stringFunc = [&received](const std::string& s) {
            received = s;
        };
        auto stringDel = MakeDelegate(stringFunc, workerThread, WAIT_INFINITE);
        stringDel(std::string("hello world"));
        DMQ_ASSERT_TRUE(received == "hello world");

        // Empty string
        stringDel(std::string(""));
        DMQ_ASSERT_TRUE(received == "");
    }

    // Array of delegates
    Del* arr = new Del[2];
    arr[0].Bind(FreeFuncInt1, workerThread);
    arr[1].Bind(FreeFuncInt1, workerThread);
    for (int i = 0; i < 2; i++)
        arr[i](TEST_INT);
    delete[] arr;

    // Test default return value (time expired before invoke).
    // Can't guarantee timeout of 0 will fail (depends on OS scheduler),
    // so loop till success is false.
    auto zeroWait = MakeDelegate(&RetVoidPtr, workerThread, chrono::milliseconds(0));
    int loops = 0;
    while (zeroWait.AsyncInvoke().has_value() && ++loops < 10) {}
    //DMQ_ASSERT_TRUE(zeroWait.IsSuccess() == false);
}

static TestClass1 testClass1;
static void DelegateMemberAsyncWaitTests()
{
    using Del = DelegateMemberAsyncWait<TestClass1, void(int)>;

    Del delegate1(&testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());
    std::invoke(delegate1, TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    delegate1.SetPriority(Priority::URGENT);
    auto delegate2 = delegate1;
    DMQ_ASSERT_TRUE(delegate1 == delegate2);
    DMQ_ASSERT_TRUE(delegate2.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate1.Empty());
    DMQ_ASSERT_TRUE(!delegate2.Empty());

    Del delegate3(&testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate3 = delegate1;
    DMQ_ASSERT_TRUE(delegate3 == delegate1);
    DMQ_ASSERT_TRUE(delegate3);

    delegate3.Clear();
    DMQ_ASSERT_TRUE(delegate3.Empty());
    DMQ_ASSERT_TRUE(!delegate3);

    auto* delegate4 = delegate1.Clone();
    DMQ_ASSERT_TRUE(*delegate4 == delegate1);
    delete delegate4;

    auto delegate5 = std::move(delegate1);
    DMQ_ASSERT_TRUE(delegate5.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate5.Empty());
    DMQ_ASSERT_TRUE(delegate1.Empty());

    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(!delegate1.IsSuccess());
    auto rv = delegate1.AsyncInvoke(TEST_INT);
    DMQ_ASSERT_TRUE(!rv.has_value());

    Del delegate6(&testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate6 = std::move(delegate2);
    DMQ_ASSERT_TRUE(!delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate2.Empty());
    DMQ_ASSERT_TRUE(delegate6 != nullptr);
    DMQ_ASSERT_TRUE(nullptr != delegate6);
    DMQ_ASSERT_TRUE(delegate2 == nullptr);
    DMQ_ASSERT_TRUE(nullptr == delegate2);

    // Compare disparate delegate types
    DelegateFunction<void(int)> other;
    DMQ_ASSERT_TRUE(!(delegate6.Equal(other)));

    delegate6 = nullptr;
    DMQ_ASSERT_TRUE(delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate6 == nullptr);

    Del delegate7(&testClass1, &TestClass1::MemberFuncInt1, workerThread, std::chrono::milliseconds(0));
    auto success = delegate7.AsyncInvoke(TEST_INT);
    //DMQ_ASSERT_TRUE(!success.has_value());

    DelegateMemberAsyncWait<Class, std::uint16_t(void)> d;
    DMQ_ASSERT_TRUE(!d);
    auto r = d();
    using ArgT = decltype(r);
#ifndef USE_ALLOCATOR
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
#endif
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::max)() == 0xffff);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_signed == false);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_exact == true);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_integer == true);
    DMQ_ASSERT_TRUE(r == 0);

    // Check for const correctness
    const Class c;
    DelegateMemberAsyncWait<const Class, std::uint16_t(void)> dConstClass;
    //dConstClass.Bind(&c, &Class::Func, workerThread);     // Not OK. Should fail compile.
    dConstClass.Bind(&c, &Class::FuncConst, workerThread);  // OK
    auto rConst = dConstClass();

    // Make sure we get a default constructed return value.
    TestReturn::val = 0;
    DelegateMemberAsyncWait<TestReturnClass, TestReturn()> testRet;
    DMQ_ASSERT_TRUE(TestReturn::val == 0);
    testRet();
    DMQ_ASSERT_TRUE(TestReturn::val == 1);

#if 0  // AsyncWait cannot return a unique_ptr
    Class c2;
    DelegateMemberAsyncWait<Class, std::unique_ptr<int>(int)> delUnique;
    auto tmp = delUnique(10);
    DMQ_ASSERT_TRUE(tmp == nullptr);
    delUnique.Bind(&c2, &Class::FuncUnique, workerThread);
    std::unique_ptr<int> up = delUnique(12);
    DMQ_ASSERT_TRUE(*up == 12);
#endif

    auto delS1 = MakeDelegate(&testClass1, &TestClass1::MemberFuncInt1, workerThread, WAIT_INFINITE);
    auto delS2 = MakeDelegate(&testClass1, &TestClass1::MemberFuncInt1_2, workerThread, WAIT_INFINITE);
    DMQ_ASSERT_TRUE(!(delS1 == delS2));

#if 0  // DelegateMemberAsyncWait can't be inserted into ordered container
    std::set<Del> setDel;
    setDel.insert(delS1);
    setDel.insert(delS2);
    DMQ_ASSERT_TRUE(setDel.size() == 2);
#endif

    delS1.Clear();
    DMQ_ASSERT_TRUE(delS1.Empty());
    std::swap(delS1, delS2);
    DMQ_ASSERT_TRUE(!delS1.Empty());
    DMQ_ASSERT_TRUE(delS2.Empty());

    const TestClass1 tcConst;
    auto delConstCheck = MakeDelegate(&tcConst, &TestClass1::ConstCheck, workerThread, WAIT_INFINITE);
    auto delConstCheckRetVal = delConstCheck(TEST_INT);
    DMQ_ASSERT_TRUE(delConstCheckRetVal == TEST_INT);

    std::function<int(int)> stdFunc = MakeDelegate(&testClass1, &TestClass1::MemberFuncIntWithReturn1, workerThread, WAIT_INFINITE);
    int stdFuncRetVal = stdFunc(TEST_INT);
    DMQ_ASSERT_TRUE(stdFuncRetVal == TEST_INT);

    SetClassSingleton setClassSingleton;
#if 0
    // ClassSingleton private constructor. Can't sent singleton as ref (&),
    // pointer (*), or pointer-to-pointer (**) since async delegate makes 
    // copy of ClassSingleton argument.
    auto& singleton = ClassSingleton::GetInstance();
    auto delRef = MakeDelegate(&setClassSingleton, &SetClassSingleton::Ref, workerThread, WAIT_INFINITE);
    auto delPtr = MakeDelegate(&setClassSingleton, &SetClassSingleton::Ptr, workerThread, WAIT_INFINITE);
    auto delPtrPtr = MakeDelegate(&setClassSingleton, &SetClassSingleton::PtrPtr, workerThread, WAIT_INFINITE);
#endif

    // Shared pointer does not copy singleton object; no copy of shared_ptr arg.
    auto singletonSp = ClassSingleton::GetInstanceSp();
    auto delShared = MakeDelegate(&setClassSingleton, &SetClassSingleton::Shared, workerThread, WAIT_INFINITE);
    delShared(singletonSp);

    // Test void* args
    Class voidTest;
    const char* str = "Hello World!";
    void* voidPtr = (void*)str;
    auto voidPtrNotNullDel = MakeDelegate(&voidTest, &Class::VoidPtrArgNotNull, workerThread, WAIT_INFINITE);
    voidPtrNotNullDel(voidPtr);
    auto voidPtrNullDel = MakeDelegate(&voidTest, &Class::VoidPtrArgNull, workerThread, WAIT_INFINITE);
    voidPtrNullDel(nullptr);

    // Test void* return
    auto retVoidPtrDel = MakeDelegate(&voidTest, &Class::RetVoidPtr, workerThread, WAIT_INFINITE);
    auto retVoidPtr = retVoidPtrDel();
    DMQ_ASSERT_TRUE(retVoidPtr != nullptr);
    const char* retStr = (const char*)retVoidPtr;
    DMQ_ASSERT_TRUE(strcmp(retStr, "Hello World!") == 0);

#if 0
    // Not supported; can't send T&& arg through message queue
    // Test rvalue ref
    auto rvalueRefDel = MakeDelegate(&FuncRvalueRef, workerThread, WAIT_INFINITE);
    int rv = TEST_INT;
    rvalueRefDel(std::move(rv));
    rvalueRefDel(12345678);
#endif

    // Array of delegates
    Del* arr = new Del[2];
    arr[0].Bind(&testClass1, &TestClass1::MemberFuncInt1, workerThread);
    arr[1].Bind(&testClass1, &TestClass1::MemberFuncInt1, workerThread);
    for (int i = 0; i < 2; i++)
        arr[i](TEST_INT);
    delete[] arr;

    // Test default return value (time expired before invoke).
    // Can't guarantee timeout of 0 will fail (depends on OS scheduler),  
    // so loop till success is false.
    auto zeroWait = MakeDelegate(&voidTest, &Class::RetVoidPtr, workerThread, chrono::milliseconds(0));
    int loops = 0;
    while (zeroWait.AsyncInvoke().has_value() && ++loops < 10) {}
    //DMQ_ASSERT_TRUE(zeroWait.IsSuccess() == false);
}

static void DelegateMemberSpAsyncWaitTests()
{
    using Del = DelegateMemberAsyncWait<TestClass1, void(int)>;

    auto testClass1 = std::make_shared<TestClass1>();

    Del delegate1(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());
    std::invoke(delegate1, TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    delegate1.SetPriority(Priority::URGENT);
    auto delegate2 = delegate1;
    DMQ_ASSERT_TRUE(delegate1 == delegate2);
    DMQ_ASSERT_TRUE(delegate2.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate1.Empty());
    DMQ_ASSERT_TRUE(!delegate2.Empty());

    Del delegate3(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate3 = delegate1;
    DMQ_ASSERT_TRUE(delegate3 == delegate1);
    DMQ_ASSERT_TRUE(delegate3);

    delegate3.Clear();
    DMQ_ASSERT_TRUE(delegate3.Empty());
    DMQ_ASSERT_TRUE(!delegate3);

    auto* delegate4 = delegate1.Clone();
    DMQ_ASSERT_TRUE(*delegate4 == delegate1);
    delete delegate4;

    auto delegate5 = std::move(delegate1);
    DMQ_ASSERT_TRUE(delegate5.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate5.Empty());
    DMQ_ASSERT_TRUE(delegate1.Empty());

    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(!delegate1.IsSuccess());
    auto rv = delegate1.AsyncInvoke(TEST_INT);
    DMQ_ASSERT_TRUE(!rv.has_value());

    Del delegate6(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate6 = std::move(delegate2);
    DMQ_ASSERT_TRUE(!delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate2.Empty());
    DMQ_ASSERT_TRUE(delegate6 != nullptr);
    DMQ_ASSERT_TRUE(nullptr != delegate6);
    DMQ_ASSERT_TRUE(delegate2 == nullptr);
    DMQ_ASSERT_TRUE(nullptr == delegate2);

    // Compare disparate delegate types
    DelegateFunction<void(int)> other;
    DMQ_ASSERT_TRUE(!(delegate6.Equal(other)));

    delegate6 = nullptr;
    DMQ_ASSERT_TRUE(delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate6 == nullptr);

    Del delegate7(testClass1, &TestClass1::MemberFuncInt1, workerThread, std::chrono::milliseconds(0));
    auto success = delegate7.AsyncInvoke(TEST_INT);
    //DMQ_ASSERT_TRUE(!success.has_value());

    DelegateMemberAsyncWait<Class, std::uint16_t(void)> d;
    DMQ_ASSERT_TRUE(!d);
    auto r = d();
    using ArgT = decltype(r);
#ifndef USE_ALLOCATOR
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
#endif
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::max)() == 0xffff);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_signed == false);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_exact == true);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_integer == true);
    DMQ_ASSERT_TRUE(r == 0);

    // Check for const correctness
    auto c = std::make_shared<const Class>();
    DelegateMemberAsyncWait<const Class, std::uint16_t(void)> dConstClass;
    //dConstClass.Bind(c, &Class::Func, workerThread);     // Not OK. Should fail compile.
    dConstClass.Bind(c, &Class::FuncConst, workerThread);  // OK
    auto rConst = dConstClass();

    // Make sure we get a default constructed return value.
    TestReturn::val = 0;
    DelegateMemberAsyncWait<TestReturnClass, TestReturn()> testRet;
    DMQ_ASSERT_TRUE(TestReturn::val == 0);
    testRet();
    DMQ_ASSERT_TRUE(TestReturn::val == 1);

#if 0  // AsyncWait cannot return a unique_ptr
    Class c2;
    DelegateMemberAsyncWait<Class, std::unique_ptr<int>(int)> delUnique;
    auto tmp = delUnique(10);
    DMQ_ASSERT_TRUE(tmp == nullptr);
    delUnique.Bind(&c2, &Class::FuncUnique, workerThread);
    std::unique_ptr<int> up = delUnique(12);
    DMQ_ASSERT_TRUE(*up == 12);
#endif

    auto delS1 = MakeDelegate(testClass1, &TestClass1::MemberFuncInt1, workerThread, WAIT_INFINITE);
    auto delS2 = MakeDelegate(testClass1, &TestClass1::MemberFuncInt1_2, workerThread, WAIT_INFINITE);
    DMQ_ASSERT_TRUE(!(delS1 == delS2));

#if 0  // DelegateMemberAsyncWait can't be inserted into ordered container
    std::set<Del> setDel;
    setDel.insert(delS1);
    setDel.insert(delS2);
    DMQ_ASSERT_TRUE(setDel.size() == 2);
#endif

    delS1.Clear();
    DMQ_ASSERT_TRUE(delS1.Empty());
    std::swap(delS1, delS2);
    DMQ_ASSERT_TRUE(!delS1.Empty());
    DMQ_ASSERT_TRUE(delS2.Empty());

    std::function<int(int)> stdFunc = MakeDelegate(testClass1, &TestClass1::MemberFuncIntWithReturn1, workerThread, WAIT_INFINITE);
    int stdFuncRetVal = stdFunc(TEST_INT);
    DMQ_ASSERT_TRUE(stdFuncRetVal == TEST_INT);

    // Array of delegates
    Del* arr = new Del[2];
    arr[0].Bind(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    arr[1].Bind(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    for (int i = 0; i < 2; i++)
        arr[i](TEST_INT);
    delete[] arr;

    // Test default return value (time expired before invoke).
    // Can't guarantee timeout of 0 will fail (depends on OS scheduler),  
    // so loop till success is false.
    auto zeroWait = MakeDelegate(testClass1, &TestClass1::MemberFuncInt1, workerThread, chrono::milliseconds(0));
    int loops = 0;
    while (zeroWait.AsyncInvoke(TEST_INT).has_value() && ++loops < 10) {}
    //DMQ_ASSERT_TRUE(zeroWait.IsSuccess() == false);
}

static void DelegateMemberAsyncWaitSpTests()
{
    // Define the delegate type explicitly
    using Del = DelegateMemberAsyncWaitSp<TestClass1, void(int)>;

    // 1. Basic Setup
    auto testClass1 = std::make_shared<TestClass1>();

    Del delegate1(testClass1, &TestClass1::MemberFuncInt1, workerThread);

    // Blocking call - waits for execution
    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    // Invoke via std::invoke
    std::invoke(delegate1, TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    // 2. Priority and Copy
    delegate1.SetPriority(Priority::URGENT);
    auto delegate2 = delegate1;
    DMQ_ASSERT_TRUE(delegate1 == delegate2);
    DMQ_ASSERT_TRUE(delegate2.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate1.Empty());
    DMQ_ASSERT_TRUE(!delegate2.Empty());

    // 3. Assignment
    Del delegate3(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    delegate3 = delegate1;
    DMQ_ASSERT_TRUE(delegate3 == delegate1);
    DMQ_ASSERT_TRUE(delegate3);

    delegate3.Clear();
    DMQ_ASSERT_TRUE(delegate3.Empty());
    DMQ_ASSERT_TRUE(!delegate3);

    // 4. Cloning
    auto* delegate4 = delegate1.Clone();
    DMQ_ASSERT_TRUE(*delegate4 == delegate1);
    delete delegate4;

    // 5. Move Semantics
    auto delegate5 = std::move(delegate1);
    DMQ_ASSERT_TRUE(delegate5.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate5.Empty());
    DMQ_ASSERT_TRUE(delegate1.Empty());

    // ==========================================================
    // 6. RETURN VALUE TEST (Alive Object)
    // ==========================================================
    {
        using DelRet = DelegateMemberAsyncWaitSp<TestClass1, int(int)>;
        // Use MakeDelegate helper if available, otherwise constructor
        DelRet delRet(testClass1, &TestClass1::MemberFuncIntWithReturn1, workerThread, WAIT_INFINITE);

        // This should block until workerThread finishes, then return the value
        int retVal = delRet(TEST_INT);
        DMQ_ASSERT_TRUE(delRet.IsSuccess());
        DMQ_ASSERT_TRUE(retVal == TEST_INT);
    }

    // ==========================================================
    // 7. THE CRITICAL TEST: Object Expiration (Zombie Object)
    // ==========================================================
    {
        using DelZombie = DelegateMemberAsyncWaitSp<TestClass1, int(int)>;
        DelZombie zombieDel;

        {
            // Create a temporary object
            auto tempObj = std::make_shared<TestClass1>();

            // Bind delegate to temporary object
            zombieDel.Bind(tempObj, &TestClass1::MemberFuncIntWithReturn1, workerThread, WAIT_INFINITE);

            // Invoke while alive - should return actual value
            int retAlive = zombieDel(TEST_INT);
            DMQ_ASSERT_TRUE(retAlive == TEST_INT);
        }
        // 'tempObj' is destroyed here. Ref count drops to 0.
        // 'zombieDel' now holds a weak_ptr to a dead object.

        // Invoke after death:
        // 1. Caller blocks.
        // 2. Worker thread attempts to lock weak_ptr -> FAILS.
        // 3. Worker signals completion immediately.
        // 4. Caller unblocks.
        // 5. Return value should be default int (0).
        int retDead = zombieDel(TEST_INT);

        // If the object is dead, the function is not invoked. 
        // The delegate system safely returns a default-constructed return value (0).
        DMQ_ASSERT_TRUE(retDead == 0);
    }

    // 8. Const Correctness
    auto c = std::make_shared<const Class>();
    DelegateMemberAsyncWaitSp<const Class, std::uint16_t(void)> dConstClass;
    // dConstClass.Bind(c, &Class::Func, workerThread);      // Not OK. Compile Error.
    dConstClass.Bind(c, &Class::FuncConst, workerThread);    // OK
    auto rConst = dConstClass();
    DMQ_ASSERT_TRUE(rConst == 0); // Assuming FuncConst returns 0

    // NOTE: std::unique_ptr return types are NOT supported in AsyncWait delegates 
    // because std::any (used for storage) requires CopyConstructible types.

    // 9. Equality Checks
    // Direct construction:
    Del delS1(testClass1, &TestClass1::MemberFuncInt1, workerThread);
    Del delS2(testClass1, &TestClass1::MemberFuncInt1_2, workerThread);

    DMQ_ASSERT_TRUE(!(delS1 == delS2));

    delS1.Clear();
    DMQ_ASSERT_TRUE(delS1.Empty());
    std::swap(delS1, delS2);
    DMQ_ASSERT_TRUE(!delS1.Empty());
    DMQ_ASSERT_TRUE(delS2.Empty());

    // 10. Timeout Test
    // Create a delegate with a 0 timeout
    Del delTimeout(testClass1, &TestClass1::MemberFuncInt1, workerThread, std::chrono::milliseconds(0));

    // Try to invoke. Depending on OS scheduler, this might succeed or fail, 
    // but the API calls should be valid.
    auto result = delTimeout.AsyncInvoke(TEST_INT);
}

static void DelegateFunctionAsyncWaitTests()
{
    using Del = DelegateFunctionAsyncWait<void(int)>;

    Del delegate1(LambdaNoCapture, workerThread);
    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());
    std::invoke(delegate1, TEST_INT);
    DMQ_ASSERT_TRUE(delegate1.IsSuccess());

    delegate1.SetPriority(Priority::URGENT);
    auto delegate2 = delegate1;
    DMQ_ASSERT_TRUE(delegate1 == delegate2);
    DMQ_ASSERT_TRUE(delegate2.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate1.Empty());
    DMQ_ASSERT_TRUE(!delegate2.Empty());

    DelegateFunctionAsyncWait<void(int)> delegate3(LambdaNoCapture, workerThread);
    delegate3 = delegate1;
    DMQ_ASSERT_TRUE(delegate3 == delegate1);
    DMQ_ASSERT_TRUE(delegate3);

    delegate3.Clear();
    DMQ_ASSERT_TRUE(delegate3.Empty());
    DMQ_ASSERT_TRUE(!delegate3);

    auto* delegate4 = delegate1.Clone();
    DMQ_ASSERT_TRUE(*delegate4 == delegate1);
    delete delegate4;

    auto delegate5 = std::move(delegate1);
    DMQ_ASSERT_TRUE(delegate5.GetPriority() == Priority::URGENT);
    DMQ_ASSERT_TRUE(!delegate5.Empty());
    DMQ_ASSERT_TRUE(delegate1.Empty());

    delegate1(TEST_INT);
    DMQ_ASSERT_TRUE(!delegate1.IsSuccess());
    auto rv = delegate1.AsyncInvoke(TEST_INT);
    DMQ_ASSERT_TRUE(!rv.has_value());

    DelegateFunctionAsyncWait<void(int)> delegate6(LambdaNoCapture, workerThread);
    delegate6 = std::move(delegate2);
    DMQ_ASSERT_TRUE(!delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate2.Empty());
    DMQ_ASSERT_TRUE(delegate6 != nullptr);
    DMQ_ASSERT_TRUE(nullptr != delegate6);
    DMQ_ASSERT_TRUE(delegate2 == nullptr);
    DMQ_ASSERT_TRUE(nullptr == delegate2);

    // Compare disparate delegate types
    DelegateFree<void(int)> other;
    DMQ_ASSERT_TRUE(!(delegate6.Equal(other)));

    delegate6 = nullptr;
    DMQ_ASSERT_TRUE(delegate6.Empty());
    DMQ_ASSERT_TRUE(delegate6 == nullptr);

    Del delegate7(LambdaNoCapture, workerThread, std::chrono::milliseconds(0));
    auto success = delegate7.AsyncInvoke(TEST_INT);
    //DMQ_ASSERT_TRUE(!success.has_value());

    auto delegate8{ delegate5 };
    DMQ_ASSERT_TRUE(delegate8 == delegate5);
    DMQ_ASSERT_TRUE(!delegate8.Empty());

    auto l = []() -> std::uint16_t { return 0; };
    DelegateFunctionAsyncWait<std::uint16_t(void)> d;
    DMQ_ASSERT_TRUE(!d);
    auto r = d();
    using ArgT = decltype(r);
#ifndef USE_ALLOCATOR
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::min)() == 0);
#endif
    DMQ_ASSERT_TRUE((std::numeric_limits<ArgT>::max)() == 0xffff);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_signed == false);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_exact == true);
    DMQ_ASSERT_TRUE(std::numeric_limits<ArgT>::is_integer == true);
    DMQ_ASSERT_TRUE(r == 0);

    // Make sure we get a default constructed return value.
    TestReturn::val = 0;
    DelegateFunctionAsyncWait<TestReturn()> testRet;
    DMQ_ASSERT_TRUE(TestReturn::val == 0);
    testRet();
    DMQ_ASSERT_TRUE(TestReturn::val == 1);

#if 0  // AsyncWait cannot return a unique_ptr
    auto c2 = std::make_shared<Class>();
    DelegateMemberAsyncWait<Class, std::unique_ptr<int>(int)> delUnique;
    auto tmp = delUnique(10);
    DMQ_ASSERT_TRUE(tmp == nullptr);
    delUnique.Bind(c2, &Class::FuncUnique, workerThread);
    std::unique_ptr<int> up = delUnique(12);
    DMQ_ASSERT_TRUE(*up == 12);
#endif

    auto delS1 = MakeDelegate(LambdaNoCapture, workerThread, WAIT_INFINITE);
    auto delS2 = MakeDelegate(LambdaNoCapture2, workerThread, WAIT_INFINITE);
    //DMQ_ASSERT_TRUE(!(delS1 == delS2));  // std::function can't distriguish difference

    // DelegateFunction has no operator< (it can't order callables), so no std::set

    delS1.Clear();
    DMQ_ASSERT_TRUE(delS1.Empty());
    std::swap(delS1, delS2);
    DMQ_ASSERT_TRUE(!delS1.Empty());
    DMQ_ASSERT_TRUE(delS2.Empty());

    // Array of delegates
    Del* arr = new Del[2];
    arr[0].Bind(LambdaNoCapture, workerThread);
    arr[1].Bind(LambdaNoCapture, workerThread);
    for (int i = 0; i < 2; i++)
        arr[i](TEST_INT);
    delete[] arr;

    // Test default return value (time expired before invoke).
    // Can't guarantee timeout of 0 will fail (depends on OS scheduler),  
    // so loop till success is false.
    auto zeroWait = MakeDelegate(LambdaNoCapture, workerThread, chrono::milliseconds(0));
    int loops = 0;
    while (zeroWait.AsyncInvoke(TEST_INT).has_value() && ++loops < 10) {}
    //DMQ_ASSERT_TRUE(zeroWait.IsSuccess() == false);

    {
        using Del = DelegateFunctionAsyncWait<int(int)>;

        Del del4([](int x) -> int { return x + 7; }, workerThread);
        DMQ_ASSERT_TRUE(del4(1) == 8);

        Del del5 = Del{ [](int x) -> int { return x + 9; }, workerThread };
        DMQ_ASSERT_TRUE(del5(1) == 10);

        int t = 5;
        Del del6 = Del{ [t](int x) -> int { return x + 9 + t; }, workerThread };
        DMQ_ASSERT_TRUE(del6(1) == 15);
    }

    {
        using Del = DelegateFunctionAsyncWait<int()>;

        auto lam = []() { return 42; };
        Del del1{ lam, workerThread };
        Del del2; //= lam;
        del2 = { lam, workerThread };
        DMQ_ASSERT_TRUE(!del1.Empty());
        DMQ_ASSERT_TRUE(del1() == 42);
        DMQ_ASSERT_TRUE(!del2.Empty());
        DMQ_ASSERT_TRUE(del2() == 42);

        Del del3 = { lam, workerThread };
        Del del13 = { []() { return 42; }, workerThread };
        DMQ_ASSERT_TRUE(!del3.Empty());
        DMQ_ASSERT_TRUE(del3() == 42);
        DMQ_ASSERT_TRUE(!del13.Empty());
        DMQ_ASSERT_TRUE(del13() == 42);

        Del del10{ lam, workerThread };
        Del del11 = { lam, workerThread };
        Del del12 = { []() { return 42; }, workerThread };
        DMQ_ASSERT_TRUE(!del10.Empty());
        DMQ_ASSERT_TRUE(del10() == 42);
        DMQ_ASSERT_TRUE(!del11.Empty());
        DMQ_ASSERT_TRUE(del11() == 42);
        DMQ_ASSERT_TRUE(!del12.Empty());
        DMQ_ASSERT_TRUE(del12() == 42);

        auto const lam2 = []() { return 42; };
        Del del4{ lam2, workerThread };
        Del del5; // = lam2;
        del5 = { lam2, workerThread };
        DMQ_ASSERT_TRUE(!del4.Empty());
        DMQ_ASSERT_TRUE(del4() == 42);
        DMQ_ASSERT_TRUE(!del5.Empty());
        DMQ_ASSERT_TRUE(del5() == 42);
        DMQ_ASSERT_TRUE(del5() == 42);
    }

    // MakeDelegate with raw lambda — no std::function wrapper required
    {
        // Inline raw lambda
        auto d1 = MakeDelegate([](int i) { DMQ_ASSERT_TRUE(i == TEST_INT); }, workerThread, WAIT_INFINITE);
        DMQ_ASSERT_TRUE(!d1.Empty());
        d1(TEST_INT);
        DMQ_ASSERT_TRUE(d1.IsSuccess());

        // Named raw lambda (auto, not std::function)
        auto rawLam = [](int i) {};
        auto d2 = MakeDelegate(rawLam, workerThread, WAIT_INFINITE);
        DMQ_ASSERT_TRUE(!d2.Empty());
        d2(TEST_INT);

        // Capturing lambda
        int captured = TEST_INT;
        auto d3 = MakeDelegate([captured](int i) {}, workerThread, WAIT_INFINITE);
        DMQ_ASSERT_TRUE(!d3.Empty());
        d3(TEST_INT);

        // Return value
        auto d4 = MakeDelegate([]() -> int { return TEST_INT; }, workerThread, WAIT_INFINITE);
        DMQ_ASSERT_TRUE(!d4.Empty());
        DMQ_ASSERT_TRUE(d4() == TEST_INT);
    }
}

// Regression test: if the target function throws while being invoked on the
// destination thread, `Invoke()` must still signal the semaphore before the
// exception propagates out. Before the fix, the signal call was skipped
// whenever the target function threw, leaving the source thread's blocking
// operator() call parked on the semaphore until m_timeout expired (or forever,
// since the default timeout is WAIT_INFINITE).
//
// Also verifies a related fix: `DelegateAsyncWaitMsg::GetInvokeSucceeded()`
// must remain false when the target throws. Before that fix, the source
// thread's operator() set `m_success = true` (and therefore IsSuccess()
// returned true) merely because the semaphore was signaled, even though the
// destination thread's target function never actually completed -- silently
// masking the exception as a successful, empty-return-value call.
//
// This deliberately calls Invoke() directly instead of going through a live
// IThread's dispatch loop and a real operator() call. Every OS thread port's
// dispatch loop (see port/os/*/Thread.cpp) treats any exception escaping a
// delegate callback as an unrecoverable application fault: it calls DMQ_ASSERT(),
// which terminates the whole process (abort() on desktop, an infinite loop on
// several embedded ports). That is correct, by-design behavior for the
// library, but it means the real end-to-end path can't be exercised inside
// this shared test binary without killing the rest of the test suite.
// Calling Invoke() directly isolates just the fix under test: the semaphore
// must be signaled, and GetInvokeSucceeded() must stay false, even when the
// target throws.
static void AsyncWaitExceptionSafetyTests()
{
    // Free function target
    {
        using Del = DelegateFreeAsyncWait<void(int)>;
        auto delegate = xmake_shared<Del>(FreeFuncThrows, workerThread, WAIT_INFINITE);
        auto msg = xmake_shared<DelegateAsyncWaitMsg<int>>(delegate, Priority::NORMAL, TEST_INT);
        msg->SetInvokerWaiting(true);

        bool caught = false;
        try {
            delegate->Invoke(msg);
        }
        catch (const std::runtime_error&) {
            caught = true;
        }
        DMQ_ASSERT_TRUE(caught);

        // The fix: the semaphore is already signaled, so a zero-timeout wait
        // succeeds immediately instead of the caller blocking until timeout.
        DMQ_ASSERT_TRUE(msg->GetSema().Wait(chrono::milliseconds(0)));
        DMQ_ASSERT_TRUE(!msg->GetInvokeSucceeded());
    }

    // Member function target
    {
        using Del = DelegateMemberAsyncWait<ThrowingClass, void(int)>;
        ThrowingClass obj;
        auto delegate = xmake_shared<Del>(&obj, &ThrowingClass::MemberFuncThrows, workerThread, WAIT_INFINITE);
        auto msg = xmake_shared<DelegateAsyncWaitMsg<int>>(delegate, Priority::NORMAL, TEST_INT);
        msg->SetInvokerWaiting(true);

        bool caught = false;
        try {
            delegate->Invoke(msg);
        }
        catch (const std::runtime_error&) {
            caught = true;
        }
        DMQ_ASSERT_TRUE(caught);
        DMQ_ASSERT_TRUE(msg->GetSema().Wait(chrono::milliseconds(0)));
        DMQ_ASSERT_TRUE(!msg->GetInvokeSucceeded());
    }

    // Shared-pointer member function target
    {
        using Del = DelegateMemberAsyncWaitSp<ThrowingClass, void(int)>;
        auto obj = std::make_shared<ThrowingClass>();
        auto delegate = xmake_shared<Del>(obj, &ThrowingClass::MemberFuncThrows, workerThread, WAIT_INFINITE);
        auto msg = xmake_shared<DelegateAsyncWaitMsg<int>>(delegate, Priority::NORMAL, TEST_INT);
        msg->SetInvokerWaiting(true);

        bool caught = false;
        try {
            delegate->Invoke(msg);
        }
        catch (const std::runtime_error&) {
            caught = true;
        }
        DMQ_ASSERT_TRUE(caught);
        DMQ_ASSERT_TRUE(msg->GetSema().Wait(chrono::milliseconds(0)));
        DMQ_ASSERT_TRUE(!msg->GetInvokeSucceeded());
    }

    // Lambda (std::function) target
    {
        using Del = DelegateFunctionAsyncWait<void(int)>;
        auto throwingLambda = [](int) { throw std::runtime_error("AsyncWait test exception"); };
        auto delegate = xmake_shared<Del>(throwingLambda, workerThread, WAIT_INFINITE);
        auto msg = xmake_shared<DelegateAsyncWaitMsg<int>>(delegate, Priority::NORMAL, TEST_INT);
        msg->SetInvokerWaiting(true);

        bool caught = false;
        try {
            delegate->Invoke(msg);
        }
        catch (const std::runtime_error&) {
            caught = true;
        }
        DMQ_ASSERT_TRUE(caught);
        DMQ_ASSERT_TRUE(msg->GetSema().Wait(chrono::milliseconds(0)));
        DMQ_ASSERT_TRUE(!msg->GetInvokeSucceeded());
    }
}

namespace AsyncWait
{
    static int Echo(int x) { return x; }

    static int SlowAnswer()
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return 42;
    }
}

// Several threads calling the same AsyncWait delegate instance (as a Signal emitted
// from several threads does) must each get their own return value. The last-call
// result used to be stored on the shared instance with no lock, so a caller could
// read another caller's value (and the std::any writes were a data race).
static void AsyncWaitConcurrentCallersTests()
{
    auto del = MakeDelegate(&AsyncWait::Echo, workerThread, WAIT_INFINITE);

    static constexpr int THREADS = 4;
    static constexpr int CALLS = 300;
    std::atomic<int> mismatches{ 0 };
    std::vector<std::thread> callers;
    for (int t = 0; t < THREADS; t++)
    {
        callers.emplace_back([&del, &mismatches, t]() {
            for (int i = 0; i < CALLS; i++)
            {
                const int arg = t * 100000 + i;
                if (del(arg) != arg)
                    mismatches++;
                auto r = del.AsyncInvoke(arg);
                if (!r.has_value() || r.value() != arg)
                    mismatches++;
            }
        });
    }
    for (auto& c : callers)
        c.join();
    DMQ_ASSERT_TRUE(mismatches.load() == 0);
}

// A timeout that expires while the target is already running: the caller waits for
// the call to finish anyway, so it must report success with the real return value
// instead of failure and a default value.
static void AsyncWaitTimeoutWhileRunningTests()
{
    auto del = MakeDelegate(&AsyncWait::SlowAnswer, workerThread, std::chrono::milliseconds(50));

    int ret = del();                       // starts at once on the idle worker, runs 300 ms
    DMQ_ASSERT_TRUE(del.IsSuccess());
    DMQ_ASSERT_TRUE(ret == 42);
    DMQ_ASSERT_TRUE(del.GetRetVal() == 42);

    auto r = del.AsyncInvoke();
    DMQ_ASSERT_TRUE(r.has_value() && r.value() == 42);
}

// dmq::util::AsyncInvoke(): issue #35 (D3, G6)
namespace AsyncInvokeHelper
{
    int Twice(int v) { return v * 2; }
    void SetOut(int& out) { out = 42; }
    void Nothing() {}
    int Slow() { std::this_thread::sleep_for(std::chrono::milliseconds(200)); return 1; }

    struct Counter {
        int count = 0;
        int Add(int n) { count += n; return count; }
        void Reset() { count = 0; }
    };
}

static void AsyncInvokeHelperTests()
{
    using namespace AsyncInvokeHelper;
    using dmq::util::AsyncInvoke;
    const auto timeout = std::chrono::seconds(5);

    // A value: std::optional holding it
    auto twice = AsyncInvoke(&Twice, workerThread, timeout, 21);
    static_assert(std::is_same_v<decltype(twice), std::optional<int>>);
    DMQ_ASSERT_TRUE(twice.has_value() && *twice == 42);

    // void: true when it ran
    auto ran = AsyncInvoke(&Nothing, workerThread, timeout);
    static_assert(std::is_same_v<decltype(ran), bool>);
    DMQ_ASSERT_TRUE(ran);

    // Out-parameters reach the caller's variable: a function, a fixed-signature lambda
    int out = 0;
    DMQ_ASSERT_TRUE(AsyncInvoke(&SetOut, workerThread, timeout, out));
    DMQ_ASSERT_TRUE(out == 42);
    int out2 = 0;
    auto setLambda = [](int& o) { o = 7; };
    DMQ_ASSERT_TRUE(AsyncInvoke(setLambda, workerThread, timeout, out2));
    DMQ_ASSERT_TRUE(out2 == 7);

    // A generic lambda still works (with copies)
    auto generic = [](auto v) { return v + 1; };
    auto g = AsyncInvoke(generic, workerThread, timeout, 1);
    DMQ_ASSERT_TRUE(g.has_value() && *g == 2);

    // Members, raw and shared pointer
    Counter counter;
    auto added = AsyncInvoke(&counter, &Counter::Add, workerThread, timeout, 3);
    DMQ_ASSERT_TRUE(added.has_value() && *added == 3);
    auto spCounter = std::make_shared<Counter>();
    DMQ_ASSERT_TRUE(AsyncInvoke(spCounter, &Counter::Add, workerThread, timeout, 5).value_or(0) == 5);
    DMQ_ASSERT_TRUE(AsyncInvoke(spCounter, &Counter::Reset, workerThread, timeout));
    DMQ_ASSERT_TRUE(spCounter->count == 0);

    // A timeout before the call starts (the worker is busy): empty, not a
    // default value, and the call is abandoned (a call already running is
    // waited for, see AsyncWaitTimeoutWhileRunningTests)
    MakeDelegate(&Slow, workerThread).AsyncInvoke();                  // occupies the worker 200 ms
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto late = AsyncInvoke(&Twice, workerThread, std::chrono::milliseconds(10), 1);
    DMQ_ASSERT_TRUE(!late.has_value());
    DMQ_ASSERT_TRUE(!AsyncInvoke(&Nothing, workerThread, std::chrono::milliseconds(10)));
    std::this_thread::sleep_for(std::chrono::milliseconds(250));   // let Slow() finish

    // A thread that isn't running: empty / false
    Thread stopped("AsyncInvokeStopped");
    DMQ_ASSERT_TRUE(!AsyncInvoke(&Twice, stopped, timeout, 1).has_value());
    DMQ_ASSERT_TRUE(!AsyncInvoke(&Nothing, stopped, timeout));

    // Null targets: not run, on any thread
    int (*nullFunc)(int) = nullptr;
    DMQ_ASSERT_TRUE(!AsyncInvoke(nullFunc, workerThread, timeout, 1).has_value());
    Counter* nullCounter = nullptr;
    DMQ_ASSERT_TRUE(!AsyncInvoke(nullCounter, &Counter::Add, workerThread, timeout, 1).has_value());
    std::shared_ptr<Counter> emptySp;
    DMQ_ASSERT_TRUE(!AsyncInvoke(emptySp, &Counter::Reset, workerThread, timeout));
    std::function<int(int)> emptyFunc;
    DMQ_ASSERT_TRUE(!AsyncInvoke(emptyFunc, workerThread, timeout, 1).has_value());

    // Called on the target thread: runs directly (no self-deadlock), null still guarded
    auto nested = AsyncInvoke([&]() -> int {
        auto inner = AsyncInvoke(&Twice, workerThread, timeout, 4);
        auto innerNull = AsyncInvoke(nullCounter, &Counter::Add, workerThread, timeout, 1);
        return (inner.value_or(0) == 8 && !innerNull.has_value()) ? 1 : 0;
    }, workerThread, timeout);
    DMQ_ASSERT_TRUE(nested.value_or(0) == 1);
}

void DelegateAsyncWaitTests()
{
    workerThread.CreateThread();

    AsyncInvokeHelperTests();

    DelegateFreeAsyncWaitTests();
    DelegateMemberAsyncWaitTests();
    DelegateMemberSpAsyncWaitTests();
    DelegateMemberAsyncWaitSpTests();
    DelegateFunctionAsyncWaitTests();
    AsyncWaitExceptionSafetyTests();
    AsyncWaitConcurrentCallersTests();
    AsyncWaitTimeoutWhileRunningTests();

    workerThread.ExitThread();
}
