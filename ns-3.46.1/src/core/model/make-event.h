/*
 * Copyright (c) 2008 INRIA
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 */

#ifndef MAKE_EVENT_H
#define MAKE_EVENT_H

#include "warnings.h"

#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>

/**
 * @file
 * @ingroup events
 * ns3::MakeEvent function declarations and template implementation.
 */

namespace ns3
{

class EventImpl;

/**
 * @ingroup events
 * Make an EventImpl from class method members which take
 * varying numbers of arguments.
 *
 * @tparam MEM \deduced The class method function signature.
 * @tparam OBJ \deduced The class type holding the method.
 * @tparam Ts \deduced Type template parameter pack.
 * @param [in] mem_ptr Class method member function pointer
 * @param [in] obj Class instance.
 * @param [in] args Arguments to be bound to the underlying function.
 * @returns The constructed EventImpl.
 */
template <typename MEM, typename OBJ, typename... Ts>
std::enable_if_t<std::is_member_pointer_v<MEM>, EventImpl*> MakeEvent(MEM mem_ptr,
                                                                      OBJ&& obj,
                                                                      Ts&&... args);

/**
 * @ingroup events
 * @defgroup makeeventfnptr MakeEvent from Function Pointers and Lambdas.
 *
 * Create EventImpl instances from function pointers or lambdas which take
 * varying numbers of arguments.
 *
 * @{
 */
/**
 * Make an EventImpl from a function pointer taking varying numbers
 * of arguments.
 *
 * @tparam Us \deduced Formal types of the arguments to the function.
 * @tparam Ts \deduced Actual types of the arguments to the function.
 * @param [in] f The function pointer.
 * @param [in] args Arguments to be bound to the function.
 * @returns The constructed EventImpl.
 */
template <typename... Us, typename... Ts>
EventImpl* MakeEvent(void (*f)(Us...), Ts... args);

/**
 * Make an EventImpl from a lambda.
 *
 * @param [in] function The lambda
 * @returns The constructed EventImpl.
 */
template <typename T>
EventImpl* MakeEvent(T function);

/**@}*/

} // namespace ns3

/********************************************************************
 *  Implementation of the templates declared above.
 ********************************************************************/

#include "event-impl.h"

namespace ns3
{

namespace internal
{

/**
 * @ingroup events
 * Helper for the MakeEvent functions which take a class method.
 *
 * This helper converts a pointer to a reference.
 *
 * This is the generic template declaration (with empty body).
 *
 * @tparam T \explicit The class type.
 */
template <typename T>
struct EventMemberImplObjTraits;

/**
 * @ingroup events
 * Helper for the MakeEvent functions which take a class method.
 *
 * This helper converts a pointer to a reference.
 *
 * This is the specialization for pointer types.
 *
 * @tparam T \explicit The class type.
 */
template <typename T>
struct EventMemberImplObjTraits<T*>
{
    /**
     * @param [in] p Object pointer.
     * @return A reference to the object pointed to by p.
     */
    static T& GetReference(T* p)
    {
        return *p;
    }
};

} // namespace internal

// The object and the arguments are stored by value (decayed, as std::bind
// stores them) directly in the event: no std::function, so no second heap
// block, and each argument is copied once (perfect forwarding) instead of
// through by-value parameters and a bind object. At invocation the stored
// values are passed as non-const lvalues, exactly as std::bind passes them.
template <typename MEM, typename OBJ, typename... Ts>
std::enable_if_t<std::is_member_pointer_v<MEM>, EventImpl*>
MakeEvent(MEM mem_ptr, OBJ&& obj, Ts&&... args)
{
    class EventMemberImpl : public EventImpl
    {
      public:
        EventMemberImpl() = delete;

        EventMemberImpl(MEM function, OBJ&& o, Ts&&... a)
            : m_function(function),
              m_obj(std::forward<OBJ>(o)),
              m_arguments(std::forward<Ts>(a)...)
        {
        }

      protected:
        ~EventMemberImpl() override
        {
        }

      private:
        void Notify() override
        {
            std::apply([this](auto&... a) { std::invoke(m_function, m_obj, a...); }, m_arguments);
        }

        MEM m_function;
        std::decay_t<OBJ> m_obj;
        std::tuple<std::decay_t<Ts>...> m_arguments;
    }* ev = new EventMemberImpl(mem_ptr, std::forward<OBJ>(obj), std::forward<Ts>(args)...);

    return ev;
}

template <typename... Us, typename... Ts>
EventImpl*
MakeEvent(void (*f)(Us...), Ts... args)
{
    class EventFunctionImpl : public EventImpl
    {
      public:
        EventFunctionImpl(void (*function)(Us...), Ts... args)
            : m_function(function),
              m_arguments(args...)
        {
        }

      protected:
        ~EventFunctionImpl() override
        {
        }

      private:
        void Notify() override
        {
            std::apply([this](Ts... args) { (*m_function)(args...); }, m_arguments);
        }

        void (*m_function)(Us...);
        std::tuple<std::remove_reference_t<Ts>...> m_arguments;
    }* ev = new EventFunctionImpl(f, args...);

    return ev;
}

template <typename T>
EventImpl*
MakeEvent(T function)
{
    class EventImplFunctional : public EventImpl
    {
      public:
        EventImplFunctional(T function)
            : m_function(function)
        {
        }

        ~EventImplFunctional() override
        {
        }

      private:
        void Notify() override
        {
            m_function();
        }

        T m_function;
    }* ev = new EventImplFunctional(function);

    return ev;
}

} // namespace ns3

#endif /* MAKE_EVENT_H */
