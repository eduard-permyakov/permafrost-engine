#
#  This file is part of Permafrost Engine. 
#  Copyright (C) 2019-2026 Eduard Permyakov 
#
#  Permafrost Engine is free software: you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation, either version 3 of the License, or
#  (at your option) any later version.
#
#  Permafrost Engine is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program.  If not, see <http://www.gnu.org/licenses/>.
# 
#  Linking this software statically or dynamically with other modules is making 
#  a combined work based on this software. Thus, the terms and conditions of 
#  the GNU General Public License cover the whole combination. 
#  
#  As a special exception, the copyright holders of Permafrost Engine give 
#  you permission to link Permafrost Engine with independent modules to produce 
#  an executable, regardless of the license terms of these independent 
#  modules, and to copy and distribute the resulting executable under 
#  terms of your choice, provided that you also meet, for each linked 
#  independent module, the terms and conditions of the license of that 
#  module. An independent module is a module which is not derived from 
#  or based on Permafrost Engine. If you modify Permafrost Engine, you may 
#  extend this exception to your version of Permafrost Engine, but you are not 
#  obliged to do so. If you do not wish to do so, delete this exception 
#  statement from your version.
#

import pf
import traceback
import sys
import _string
import abc
import array
import collections
import functools
import gc
import io
import itertools
import operator
import types
import weakref


def test_pickle_int():

    i1 = -259
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert i1 == i2

    i1 = 0x556789
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert i1 == i2

    print("Int pickling OK!")

def test_pickle_long():

    l1 = 1 << 32
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    print("Long pickling OK!")

def test_pickle_string():

    s1 = "Hello World!"
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    s1 = ""
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    s1 = "\"This is a weird string\"\n"
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    print("String pickling OK!")

def test_pickle_unicode():

    u1 = 'abcdefg'
    s = pf.pickle_object(u1)
    u2 = pf.unpickle_object(s)
    assert u1 == u2

    u1 = '\u043F\u0440\u0438\u0432\u0435\u0442'
    s = pf.pickle_object(u1)
    u2 = pf.unpickle_object(s)
    assert u1 == u2

    u1 = '\n\n'
    s = pf.pickle_object(u1)
    u2 = pf.unpickle_object(s)
    assert u1 == u2

    print("Unicode pickling OK!")

def test_pickle_tuple():

    t1 = ()
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2

    t1 = (0, 1, 2)
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2

    t1 = (0, 1, ("Hello", "World", "!", (2, 3, ())))
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2

    #Self referencing
    l = []
    t1 = (1, 2, l)
    l.append(t1)
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert repr(t1) == repr(t2) # Can't compare directly due to recursive def
    assert t2 is t2[2][0]

    a = 1
    t1 = (a, a, a)
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2
    assert t2[0] is t2[1]
    assert t2[1] is t2[2]

    print("Tuple pickling OK!")

def test_pickle_list():

    l1 = []
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    l1 = [1, 2, 3, "Hello", "World", (1, 2), [3], [[[9]]], "!", (1, [120])]
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    #self referencing
    l1 = []
    l1.append(l1)
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert repr(l1) == repr(l2) # Can't compare directly due to recursive def
    assert l2 is l2[0]

    print("List pickling OK!")

def test_pickle_dict():

    d1 = {}
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert d1 == d2

    a = "same",
    d1 = {
        "Hello" : "World",
        "Apple" : "Orange",
        a       : a,
        99      : 12356,
        100     : (1, 2, 3),
        101     : {0 : {}, 1 : {}}
    }
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert d1 == d2

    #self referencing
    d1 = {}
    d1["key"] = d1
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert repr(d1) == repr(d2)
    assert d2 is d2["key"]

    print("Dict pickling OK!")

def test_pickle_set():

    s1 = set({1,2,3,4,5,"Hello World"})
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    print("Set pickling OK!")

def test_pickle_frozenset():

    f1 = frozenset({1,2,3,4,5,"Hello World"})
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    print("Frozenset pickling OK!")

def test_pickle_cfunction():

    f1 = locals
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    f1 = globals
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    f1 = pf.pickle_object
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    print("Built-in function pickling OK!")

def test_pickle_code():

    def testfunc(a, b):
        return a + b

    c1 = testfunc.__code__
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1 == c2

    print("Code pickling OK!")

def test_pickle_function():

    def testfunc(a, b):
        return a + b

    f1 = testfunc
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1(1, 3) == f2(1, 3)

    #test closure
    def outer():
        a = 5
        def inner(num):
            return a + num
        return inner

    f1 = outer()
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1(15) == f2(15)

    #test function decorator
    def test_decorator(func):
        def triple(num):
            return 3*func(num)
        return triple

    @test_decorator
    def double(num):
        return 2*num

    f1 = double
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1(9) == f2(9)

    #test pickling default args
    def testfunc2(num=5, word='test'):
        return num*word

    f1 = testfunc2
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1() == f2()
    assert f1(num=3) == f2(num=3)

    print("Function pickling OK!")

def test_pickle_class():

    class TestClass:
        clsattr = 'Hello'
        def __init__(self):
            self.a = 1
            self.b = 2
            self.c = ("Hello World", 1, 2)

    c1 = TestClass
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1.clsattr == c2.clsattr

    print("Class pickling OK!")

def test_pickle_instance():

    class TestClass:
        clsattr = 'Hello'
        def __init__(self, a, b):
            self.a = a
            self.b = b

    i1 = TestClass(25, 'Test123')
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert type(type(i1)) == type(type(i2))
    assert i1.__class__.__name__ == i2.__class__.__name__
    assert i1.clsattr == i2.clsattr
    assert i1.a == i2.a
    assert i1.b == i2.b

    print("Instance pickling OK!")

def test_pickle_type():

    # Built-in types
    t1 = object
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2

    t1 = dict
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2

    #User-defined types
    class TestClass:
        clsattr = 'Hello'
        def __init__(self):
            self.a = 1
            self.b = 2
            self.c = 3

    t1 = TestClass
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)

    assert t1.clsattr == t2.clsattr
    i1, i2 = t1(), t2()
    assert i1.a == i2.a
    assert i1.b == i2.b
    assert i1.c == i2.c

    #Sublcasses of builtins
    class UserDict(dict):
        def __init__(self, *args):
            super().__init__(*args)
            self.customattr = 123

    t1 = UserDict
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)

    i1 = t1({'a':1})
    i2 = t2({'a':1})
    assert i1.customattr == i2.customattr
    assert i1['a'] == i2['a']

    #Type with '__slots__'
    class SlotsType:
        __slots__ = ['a', 'b']
        def __init__(self):
            self.a = 1
            self.b = 2

    t1 = SlotsType
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1.__slots__ == t2.__slots__

    i1, i2 = t1(), t2()
    assert i1.a == i2.a
    assert i1.b == i2.b
    try:
        setattr(i2, 'c', 3)
    except AttributeError:
        pass
    else:
        raise Exception("Able to set non-slot attribute: __slots__ not properly saved")

    # Make sure excess attributes are deleted
    e1 = Exception('test123')
    e1.message = 'test123'
    del e1.message
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert not hasattr(e2, 'message')

    print("Type pickling OK!")

def test_pickle_bool():

    b1 = True
    s = pf.pickle_object(b1)
    b2 = pf.unpickle_object(s)
    assert b1 == b2

    b1 = False
    s = pf.pickle_object(b1)
    b2 = pf.unpickle_object(s)
    assert b1 == b2

    print("Bool pickling OK!")

def test_pickle_bytearray():

    b1 = bytearray(b'\x00\x01\x02\x03')
    s = pf.pickle_object(b1)
    b2 = pf.unpickle_object(s)
    assert b1 == b2

    print("Bytearray pickling OK!")

def test_pickle_baseobject():

    o1 = object()
    s = pf.pickle_object(o1)
    o2 = pf.unpickle_object(s)
    assert type(o1) == type(o2)

    print("Base object pickling OK!")

def test_pickle_notimplemented():

    n1 = NotImplemented
    s = pf.pickle_object(n1)
    n2 = pf.unpickle_object(s)
    assert n1 is n2

    print("NotImplemented pickling OK!")

def test_pickle_ellipsis():

    e1 = Ellipsis
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert e1 is e2

    print("Ellipsis pickling OK!")

def test_pickle_sysintinfo():

    l1 = sys.int_info
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    print("sys.int_info pickling OK!")

def test_pickle_sysfloatinfo():

    l1 = sys.float_info
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    print("sys.float_info pickling OK!")

def test_pickle_importers():

    # There is no 'imp.NullImporter' any more: an importer without the module is what finds nothing
    for n1 in sys.meta_path:
        s = pf.pickle_object(n1)
        n2 = pf.unpickle_object(s)
        assert n1 is n2
        assert n2.find_spec("__test__") is None

    print("Importer pickling OK!")

def test_pickle_sys_singleton_namedtuples():

    o1 = sys.version_info
    s = pf.pickle_object(o1)
    o2 = pf.unpickle_object(s)
    assert o1 == o2

    o1 = sys.flags
    s = pf.pickle_object(o1)
    o2 = pf.unpickle_object(s)
    assert o1 == o2

    print("sys singleton named tuple pickling OK!")

def test_pickle_cell():

    def outer():
        a = 5
        def inner(num):
            return a + num
        return inner

    c1 = outer().__closure__
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1 == c2

    print("Cell pickling OK!")

def test_pickle_member_descriptor():

    m1 = SyntaxError.text
    assert repr(m1)[1:].startswith('member')
    s = pf.pickle_object(m1)
    m2 = pf.unpickle_object(s)
    assert type(m1) == type(m2)
    assert m1.__name__ == m2.__name__

    class Subclass(SyntaxError):
        pass

    m1 = Subclass.text
    assert repr(m1)[1:].startswith('member')
    s = pf.pickle_object(m1)
    m2 = pf.unpickle_object(s)
    assert type(m1) == type(m2)
    assert m1.__name__ == m2.__name__

    print("Member descriptor pickling OK!")

def test_pickle_getset_descriptor():

    class TestClass:
        clsattr = 'Hello'
        def __init__(self):
            self.a = 1
            self.b = 2
            self.c = 3

    d1 = TestClass.__dict__['__dict__']
    assert repr(d1)[1:].startswith('attribute')
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert type(d1) == type(d2)
    assert d1.__name__ == d2.__name__
    assert d1.__objclass__.__name__ == d2.__objclass__.__name__

    print("GetSet descriptor pickling OK!")

def test_pickle_file():

    for f in [sys.stdin, sys.stdout, sys.stderr]:
        f1 = f
        s = pf.pickle_object(f1)
        f2 = pf.unpickle_object(s)
        assert f1 == f2

    print("File pickling OK!")

def test_pickle_super():

    class Root:
        def foo(self):
            return "Root.foo"

    class Left(Root):
        def foo(self):
            return "Left.foo-" + super(Left, self).foo()

    class Right(Root):
        def foo(self):
            return "Right.foo-" + super(Right, self).foo()

    class Final(Left, Right):
        def foo(self):
            return "Final.foo-" + super(Final, self).foo()

    f = Final()

    s1 = super(Final, f)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1.foo() == s2.foo()

    s1 = super(Left, f)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1.foo() == s2.foo()

    s1 = super(Right, f)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1.foo() == s2.foo()

    print("Super pickling OK!")

def test_pickle_classmethod():

    class ClassMethodTestClass:
        @classmethod
        def test_cls_method(cls):
            return 'this is a %s class method' % str(cls)

        def test_instance(self):
            return 'this is a %s instance method' % str(self)

    c1 = classmethod(ClassMethodTestClass.test_cls_method)
    assert repr(c1)[1:].startswith("classmethod")
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1.__func__.__name__ == c2.__func__.__name__

    cls1 = ClassMethodTestClass
    s = pf.pickle_object(cls1)
    cls2 = pf.unpickle_object(s)
    assert cls1.test_cls_method() == cls2.test_cls_method()

    print("Classmethod pickling OK!")

def test_pickle_wrapper_descriptor():

    d1 = object.__delattr__
    assert repr(d1)[1:].startswith("slot wrapper")
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert d1 == d2

    print("Wrapper descriptor pickling OK!")

def test_pickle_method_wrapper():

    class TestClass: pass
    inst = TestClass()

    d1 = inst.__setattr__
    assert repr(d1)[1:].startswith("method-wrapper")
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)

    assert d1.__name__ == d2.__name__
    d2('test', 123)
    assert d2.__self__.test == 123

    print("Method-wrapper (slot method) pickling OK!")

def test_pickle_range():

    r1 = range(1, 10, 2)
    s = pf.pickle_object(r1)
    r2 = pf.unpickle_object(s)
    assert repr(r1) == repr(r2)
    assert list(r1) == list(r2)

    print("Range pickling OK!")

def test_pickle_slice():

    s1 = slice(2, 6, 2)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert repr(s1) == repr(s2)

    l = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9]
    assert l[s2] == [2, 4]

    s1 = slice('Hello World', slice(1, 5), 123)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert repr(s1) == repr(s2)

    print("Slice pickling OK!")

def test_pickle_staticmethod():

    class TestClass:
        def __new__(cls):
            ret = object.__new__(cls)
            ret.myattr = 'Hello World'
            return ret
        @staticmethod
        def test_static_method(a):
            return "staticmethod with arg %s" % repr(a)

    s1 = staticmethod(TestClass.test_static_method)
    assert repr(s1)[1:].startswith('staticmethod')
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert repr(s2)[1:].startswith('staticmethod')

    c1 = TestClass
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1.test_static_method(123) == c2.test_static_method(123)

    inst = c2()
    assert inst.myattr == 'Hello World'

    print("staticmethod pickling OK!")

def test_pickle_buffer():

    text = b'Hello World'

    # What 'buffer(text, 6, 5)' was
    b1 = memoryview(text)[6:6+5]
    s = pf.pickle_object(b1)
    b2 = pf.unpickle_object(s)
    assert bytes(b2) == b'World'
    assert b2.obj == text

    print("buffer pickling OK!")

def test_pickle_memoryview():

    data = bytearray(b'\x00\x01\x02\x03\x04\x05\x06\x07')

    m1 = memoryview(data)
    s = pf.pickle_object(m1)
    m2 = pf.unpickle_object(s)

    assert len(m1) == len(m2)
    for i in range(len(m1)):
        assert m1[i] == m2[i]

    print("memoryview pickling OK!")

def test_pickle_property():

    class PropertyClass:

        def __init__(self):
            self.__dict__['prop'] = 'default'

        @property
        def prop(self):
            return 'GET.' + self.__dict__['prop']

        @prop.setter
        def prop(self, val):
            self.__dict__['prop'] = 'SET.' + val

        @prop.deleter
        def prop(self):
            self.__dict__['prop'] = 'DEL.' + self.__dict__['prop']

    p1 = PropertyClass.prop
    assert repr(p1)[1:].startswith('property')
    s = pf.pickle_object(p1)
    p2 = pf.unpickle_object(s)

    obj = PropertyClass()
    val = p2.fget(obj)
    assert val == 'GET.default'
    p2.fset(obj, 'permafrost engine')
    val = p2.fget(obj)
    assert val == 'GET.SET.permafrost engine'

    print("property pickling OK!")

def test_pickle_enumerate():

    e1 = enumerate([0,1,9], 0)
    assert next(e1) == (0, 0)
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert next(e2) == (1, 1)
    assert next(e2) == (2, 9)

    print("enumerate pickling OK!")

def test_pickle_float():

    f1 = 15934.234349
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    print("Float pickling OK!")

def test_pickle_complex():

    c1 = complex(1.23223, 0.09833)
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1 == c2

    print("Complex pickling OK!")

def test_pickle_mappingproxy():

    class TestClass:
        """ Test docstring """
        pass

    d1 = TestClass.__dict__
    assert repr(d1).startswith("mappingproxy")
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert type(d1) == type(d2)
    assert d1['__doc__'] == d2['__doc__']

    print("mappingproxy pickling OK!")

def test_pickle_reversed():

    r1 = reversed((1,2,3))
    assert next(r1) == 3
    assert repr(r1)[1:].startswith('reversed')
    s = pf.pickle_object(r1)
    r2 = pf.unpickle_object(s)
    assert next(r2) == 2
    assert next(r2) == 1
    try:
        next(r2)
    except StopIteration:
        pass
    else:
        raise Exception("Unexpected item from reversed object")

    print("reversed pickling OK!")

def test_pickle_generator():

    def whole_nums_gen():
        num = 0
        while True:
            yield num
            num += 1

    g1 =  whole_nums_gen()
    assert repr(g1)[1:].startswith('generator')
    assert next(g1) == 0
    s = pf.pickle_object(g1)
    g2 = pf.unpickle_object(s)
    assert next(g2) == 1
    assert next(g2) == 2

    def mult_inputs():
        # the iterators for the 2 lists will be on the
        # generator frame's valuestack
        for i in [1,2]:
            for j in [9,4]:
                x = yield
                yield x * (i + j)

    g1 = mult_inputs()
    g1.send(None)
    assert g1.send(4) == 4*(1+9)
    next(g1)
    assert g1.send(2) == 2*(1+4)

    s = pf.pickle_object(g1)
    g2 = pf.unpickle_object(s)

    next(g2)
    assert g2.send(8) == 8*(2+9)
    next(g2)
    assert g2.send(1) == 1*(2+4)
    try:
        g2.send(0)
    except StopIteration:
        pass
    else:
        raise Exception("Unpickled generator yielded unexpected value")

    s = pf.pickle_object(g2)
    g2 = pf.unpickle_object(s)
    try:
        g2.send(0)
    except StopIteration:
        pass
    else:
        raise Exception("Unpickled generator yielded unexpected value")

    print("Generator pickling OK!")

def test_pickle_frame():

    # get the current stack frame (the one we are in)
    # storing a reference to the frame in the frame's own locals creates a cyclic reference
    f1 = sys._getframe()
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1.f_code.co_code == f2.f_code.co_code

    def func():
        loc1 = 2 * 2
        loc2 = 'Hello' + ' ' + 'World'
        s = pf.pickle_object(sys._getframe())
        loc3 = 'Should not be in frame snapshot'
        loc4 = 'Should not be in frame snapshot'
        return s

    s = func()
    f2 = pf.unpickle_object(s)
    assert f2.f_code.co_code == func.__code__.co_code
    assert len(f2.f_locals) == 2
    assert f2.f_locals['loc1'] == 4
    assert f2.f_locals['loc2'] == 'Hello World'

    print("Frame pickling OK!")

def test_pickle_traceback():

    try:
        1/0
    except ZeroDivisionError as e:
        t1 = e.__traceback__

    assert repr(t1)[1:].startswith('traceback')
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)

    assert t2.tb_frame.f_code.co_code == t1.tb_frame.f_code.co_code
    assert t2.tb_lasti == t1.tb_lasti
    assert t2.tb_lineno == t1.tb_lineno

    print("Traceback pickling OK!")

def test_pickle_weakref():

    class TestWeakrefClass:
        def __init__(self, a):
            self.a = a

    a = TestWeakrefClass(456123)

    w1 = weakref.ref(a)
    s = pf.pickle_object(w1)
    w2 = pf.unpickle_object(s)

    # w2 should be 'None' when dereferenced. This makes sense
    # since when the root of the picked hierarchy is a weak
    # reference, it alone will not retain the objects it is
    # referencing. They will be pickled and unpickled, but
    # will have their reference counting reach 0 during
    # unpickling
    assert w2() is None

    # But if something else retains the referent, the weakref
    # relationship should be preserved
    l1 = [a, w1]
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)

    assert type(l2[1]) == type(w1)
    assert l2[0] == l2[1]()

    print("Weakref pickling OK!")

def test_pickle_weak_proxy():

    def func():
        return 'Hello World'

    w1 = weakref.proxy(func)
    assert 'CallableProxyType' in repr(type(w1))
    s = pf.pickle_object(w1)
    w2 = pf.unpickle_object(s)
    try:
        w2()
    except ReferenceError:
        pass
    else:
        raise Exception("Unexpected dereferencing possible!")

    class Wrapper:
        pass

    obj = Wrapper()
    wo = weakref.proxy(obj)
    assert 'ProxyType' in repr(type(wo))

    l1 = [func, w1, obj, wo]
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)

    assert l2[0]() == l2[1]()
    assert l2[2].__repr__.__self__ == l2[3].__repr__.__self__

    print("Weak Proxy pickling OK!")

def test_pickle_dictviews():

    d = {
        'a' : 1,
        'b' : 2,
        'c' : 3,
    }

    d1 = d.keys()
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert len(d1) == len(d2)
    for k in d2:
        assert k in d1

    d1 = d.values()
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert len(d1) == len(d2)
    for k in d2:
        assert k in d1

    d1 = d.items()
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert len(d1) == len(d2)
    for k in d2:
        assert k in d1

    print("dict view pickling OK!")

def test_pickle_iterators():

    #listiterator
    l1 = iter([1,2,3])
    assert next(l1) == 1
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert next(l2) == 2
    assert next(l2) == 3
    try:
        next(l2)
    except StopIteration:
        pass
    else:
        raise Exception("Unexpected item returned by iterator")

    l1 = iter([])
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    try:
        next(l2)
    except StopIteration:
        pass
    else:
        raise Exception("Unexpected item returned by iterator")

    #callable-iterator
    class Counter:
        def __init__(self):
            self.idx = 0
        def __call__(self):
            ret = self.idx
            self.idx += 1
            return ret

    i1 = iter(Counter(), 5)
    assert next(i1) == 0
    assert next(i1) == 1
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == 2
    assert next(i2) == 3
    assert next(i2) == 4
    try:
        next(i2)
    except StopIteration:
        pass
    else:
        raise Exception("callable-iterator yielded unexpected value")

    #iterator
    m = memoryview(b'Hello')
    i1 = iter(m)
    assert next(i1) == ord('H')
    assert next(i1) == ord('e')
    assert next(i1) == ord('l')
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == ord('l')
    assert next(i2) == ord('o')
    try:
        next(i2)
    except StopIteration:
        pass
    else:
        raise Exception("iterator yielded unexpected value")

    #bytearray_iterator
    b = bytearray(b'\x01\x02')
    i1 = iter(b)
    assert next(i1) == 1
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == 2

    #tupleiterator
    t = (1,2,3)
    i1 = iter(t)
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == 1
    assert next(i2) == 2
    assert next(i2) == 3

    #listreverseiterator
    i1 = iter(reversed([1,2,3]))
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == 3
    assert next(i2) == 2
    assert next(i2) == 1

    d = {'a' : 1, 'b' : 2, 'c' : 3}

    #dictionary-keyiterator
    i1 = iter(d.keys())
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)

    #dictionary-valueiterator
    i1 = iter(d.values())
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)

    #dictionary-itemiterator
    i1 = iter(d.items())
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)

    #setiterator
    i1 = iter(set((1,2,3)))
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)
    assert next(i1) == next(i2)

    #fieldnameiterator
    i1 = _string.formatter_field_name_split("{arr[0].} {arr[1].}")[1]
    assert next(i1) == (False, 0)
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == (True, '} {arr')
    assert next(i2) == (False, 1)
    assert next(i2) == (True, '}')

    #formatteriterator
    i1 = _string.formatter_parser("{arr[0].} {arr[1].}")
    assert next(i1) == ('', 'arr[0].', '', None)
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert next(i2) == (' ', 'arr[1].', '', None)
    try:
        next(i2)
    except StopIteration:
        pass
    else:
        raise Exception("formatteriterator yielded unexpected item")

    print("iterator pickling OK!")

def test_pickle_exceptions():

    e1 = Exception('test123')
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert type(e1) == type(e2)
    assert e1.args == e2.args

    e1 = StopIteration(123)
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert type(e1) == type(e2)
    assert e1.args == e2.args

    e1 = BytesWarning(123)
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert type(e1) == type(e2)
    assert e1.args == e2.args

    e1 = KeyboardInterrupt(123)
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert type(e1) == type(e2)
    assert e1.args == e2.args

    print("Exception pickling OK!")

def test_pickle_builtin_method():

    fs = frozenset([1, 2, 3, 4, 5])
    m1 = fs.__contains__
    s = pf.pickle_object(m1)
    m2 = pf.unpickle_object(s)
    assert 'built-in method __contains__' in repr(m2)
    assert m1(1) == m2(1)
    assert m1(9) == m2(9)

    print("Built-in method pickling OK!")

def test_pickle_operator_builtins():

    f1 = operator.itemgetter(1)
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1([0,1,2]) == f2([0,1,2])

    f1 = operator.methodcaller('lower')
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1('TEST') == f2('TEST')

    f1 = operator.attrgetter('__class__')
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1(1) == f2(1)

    print("operator module builtins pickling OK!")

def test_pickle_builtin_subclasses():

    class UserList(list):
        def __init__(self, *args):
            super().__init__(*args)
            self.customattr = 456

    l1 = UserList([1,2,'abc'])
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2
    assert l1.customattr == l2.customattr

    # self-referencing
    l1 = UserList()
    l1.append(l1)
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert repr(l1) == repr(l2)
    assert l1 == l1[0]
    assert l2 == l2[0]

    class UserType(type):
        pass

    t1 = UserType('testtype', (UserList,), dict(testattr=1))
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)

    assert t1([1,2,'abc']) == t2([1,2,'abc'])
    assert repr(t1) == repr(t2)
    assert t1().testattr == t2().testattr

    class UserString(str):
        pass

    s1 = UserString('Hello World')
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    class UserByteArray(bytearray):
        pass

    b1 = UserByteArray(b'abc')
    s = pf.pickle_object(b1)
    b2 = pf.unpickle_object(s)
    assert b1 == b2
    assert repr(type(b1)) == repr(type(b2))

    class UserSuper(super):
        pass

    s1 = UserSuper(UserSuper)
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert repr(s1.__class__) == repr(s2.__class__)
    assert s2.__self__ is None and s2.__thisclass__.__name__ == 'UserSuper'

    class UserDict(dict):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            self.customattr = 123

    d1 = UserDict(a=1, b=2, c=3)
    s = pf.pickle_object(d1)
    d2 = pf.unpickle_object(s)
    assert d1['a'] == d2['a']
    assert d1['b'] == d2['b']
    assert d1['c'] == d2['c']

    class UserSet(set):
        pass

    s1 = UserSet((1,2,'Hello World'))
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    class UserFrozenSet(frozenset):
        pass

    s1 = UserFrozenSet((1,2,'Hello World'))
    s = pf.pickle_object(s1)
    s2 = pf.unpickle_object(s)
    assert s1 == s2

    class UserUnicode(str):
        pass

    u1 = UserUnicode('Permafrost Engine is the greatest. Yup.')
    s = pf.pickle_object(u1)
    u2 = pf.unpickle_object(s)
    assert u1 == u2

    class UserStaticMethod(staticmethod):
        num_accesses = 0
        def __get__(self, *args):
            UserStaticMethod.num_accesses += 1
            return super().__get__(*args)

    class TestClass:
        cls = UserStaticMethod
        @UserStaticMethod
        def foo(arg):
            return arg * 2

    i1 = TestClass()
    assert i1.foo(1) == 2

    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)

    assert i2.cls.num_accesses == 1
    assert i2.foo(2) == 4
    assert i2.foo(3) == 6
    assert i2.foo('hi') == 'hihi'
    assert i2.cls.num_accesses == 4

    class UserComplex(complex):
        pass

    c1 = UserComplex(1,2)
    s = pf.pickle_object(c1)
    c2 = pf.unpickle_object(s)
    assert c1 == c2

    class UserFloat(float):
        pass

    f1 = UserFloat(1.2345)
    s = pf.pickle_object(f1)
    f2 = pf.unpickle_object(s)
    assert f1 == f2

    class UserLong(int):
        pass

    l1 = UserLong(1 << 32)
    s = pf.pickle_object(l1)
    l2 = pf.unpickle_object(s)
    assert l1 == l2

    class UserInt(int):
        pass

    i1 = UserInt(-234343)
    s = pf.pickle_object(i1)
    i2 = pf.unpickle_object(s)
    assert i1 == i2

    class UserTuple(tuple):
        def __new__(cls, items):
            t = tuple(items)
            return super().__new__(cls, t + ('EXTRAITEM',))

    t1 = UserTuple([1,2,3])
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert t1 == t2
    assert t2[3] == 'EXTRAITEM'
    t3 = t2.__class__([4,5])
    assert t3 == (4,5,'EXTRAITEM')

    # self-referencing
    l = []
    t1 = UserTuple([1,l])
    l.append(t1)
    s = pf.pickle_object(t1)
    t2 = pf.unpickle_object(s)
    assert repr(t1) == repr(t2)
    assert t2[1][0] == t2

    class UserEnumerate(enumerate):
        pass

    e1 = UserEnumerate([1,2,7])
    next(e1)
    s = pf.pickle_object(e1)
    e2 = pf.unpickle_object(s)
    assert next(e2) == (1,2)
    assert next(e2) == (2,7)

    class UserReversed(reversed):
        pass

    r1 = UserReversed([1,2,3])
    assert next(r1) == 3
    s = pf.pickle_object(r1)
    r2 = pf.unpickle_object(s)
    assert next(r2) == 2
    assert next(r2) == 1

    # gratz. we just passed the most sophisticated pickling test cases
    # known to mankind
    print("Builtin subclass pickling OK!")

def test_pickle_descr_side_effects():

    class UserDescr:
        def __get__(self, obj, objtype):
            raise RuntimeError('getting illegal attr')
        def __set__(self, obj, name):
            raise RuntimeError('setting illegal attr')

    class TestClass:
        desc = UserDescr()

    inst1 = TestClass()
    s = pf.pickle_object(inst1)
    inst2 = pf.unpickle_object(s)

    try:
        inst2.desc
    except RuntimeError as e:
        # accessing the descriptor gives the
        # expected exception
        assert str(e) == 'getting illegal attr'
    else:
        raise RuntimeError

    print("Descriptor pickling OK!")

# What the language has had since 2.7

def raises(exc, func, *args):
    try:
        func(*args)
    except exc as e:
        return e
    raise Exception("%s expected" % exc.__name__)

def copied(obj):
    return pf.unpickle_object(pf.pickle_object(obj))

def finish(coro, *args):
    """ Resume a coroutine that is to return, and give what it returns """
    return raises(StopIteration, coro.send, *(args or (None,))).value

def drain(coro):
    """ Run to its end what does not take being closed where it is suspended """
    steps = []
    while True:
        try:
            steps.append(coro.send(None))
        except StopIteration:
            return steps

class Suspend:
    """ Awaited, gives control to who drives the coroutine and returns what that one sends """
    def __init__(self, tag):
        self.tag = tag
    def __await__(self):
        return (yield self.tag)

def test_pickle_bytes():

    for b1 in [b'', b'a', b'\x00\xff raw \x80', bytes(range(256))]:
        b2 = copied(b1)
        assert type(b2) is bytes
        assert b1 == b2

    # The same bytes in two places stay the same
    b1 = b'some shared bytes'
    l2 = copied([b1, b1])
    assert l2[0] is l2[1]

    class UserBytes(bytes):
        pass

    b1 = UserBytes(b'abc')
    b1.tag = b1
    b2 = copied(b1)
    assert b2 == b'abc' and b2.tag is b2

    print("Bytes pickling OK!")

def test_pickle_text():

    for s1 in ['\x00', '\xe9', '\u043f\u0440\u0438', '\U0001f43b', 'a\udc80b', 'A' * 100000]:
        assert copied(s1) == s1

    print("Text pickling OK!")

def test_pickle_big_numbers():

    for n1 in [1 << 30, -(1 << 60), 3 ** 1000, -(7 ** 500)]:
        assert copied(n1) == n1
    for f1 in [float('inf'), -0.0, 5e-324]:
        assert repr(copied(f1)) == repr(f1)
    assert repr(copied(float('nan'))) == 'nan'

    print("Big number pickling OK!")

def test_pickle_dict_order():

    d1 = {'z': 1, 'a': 2, 'm': 3}
    del d1['a']
    d1['b'] = 4
    d1['a'] = 5
    d2 = copied(d1)
    assert list(d2) == ['z', 'm', 'b', 'a']

    # What is shared stays so
    key = ('k', (1, 2))
    d2 = copied({key: [key], 'again': key})
    k2 = next(iter(d2))
    assert d2[k2][0] is k2 and d2['again'] is k2

    print("Dict order pickling OK!")

def test_pickle_frozendict():

    inner = []
    f1 = frozendict(a=1, b=inner)
    f2 = copied(f1)
    assert type(f2) is frozendict
    assert f1 == f2

    f1 = frozendict(a=1, b=(2, 3))
    f2 = copied({f1: 'as a key'})
    assert f2[f1] == 'as a key'

    # Within itself
    f1 = frozendict(me=inner)
    inner.append(f1)
    f2 = copied(f1)
    assert f2['me'][0] is f2

    print("frozendict pickling OK!")

def test_pickle_live_dictviews():

    d1 = {'a': 1, 'b': 2}
    views = [d1, d1.keys(), d1.values(), d1.items()]
    d2, keys, values, items = copied(views)
    d2['c'] = 3
    assert list(keys) == ['a', 'b', 'c']
    assert list(values) == [1, 2, 3]
    assert ('c', 3) in items
    assert keys & {'a', 'z'} == {'a'}
    assert keys.mapping['c'] == 3

    r1 = reversed(d1)
    assert next(r1) == 'b'
    assert list(copied(r1)) == ['a']

    print("Live dict view pickling OK!")

def test_pickle_dict_changed_under_iterator():

    d1 = {'a': 1, 'b': 2, 'c': 3}
    i1 = iter(d1)
    next(i1)
    d2, i2 = copied([d1, i1])
    d2['d'] = 4
    assert 'changed size' in str(raises(RuntimeError, next, i2))

    print("Dict iterator check pickling OK!")

def test_pickle_generator_in_try():

    def steps(log):
        try:
            try:
                yield 'body'
                raise KeyError('inner')
            except KeyError as e:
                # Suspended in a handler: the exception being handled is part of the state
                got = yield 'handler'
                log.append((got, repr(e), repr(sys.exception())))
                raise ValueError('second') from e
            finally:
                yield 'finally'
                log.append('left')
        except ValueError as e:
            log.append(repr(e.__cause__))
        else:
            log.append('never')
        return 'done'

    def advance(gen, seen):
        seen.append(gen.send('sent' if len(seen) == 2 else None))

    # From each of the places where it can stop
    for stop in range(4):
        log, seen = [], []
        g1 = steps(log)
        for _ in range(stop):
            advance(g1, seen)
        g2, log2, seen2 = copied([g1, log, seen])
        for gen, log, seen in ((g2, log2, seen2), (g1, log, seen)):
            while len(seen) < 3:
                advance(gen, seen)
            assert raises(StopIteration, next, gen).value == 'done'
            assert seen == ['body', 'handler', 'finally']
            assert log == [('sent', "KeyError('inner')", "KeyError('inner')"), 'left', "KeyError('inner')"]

    print("Generator in try pickling OK!")

def test_pickle_generator_thrown_into():

    def guarded():
        while True:
            try:
                yield 'waiting'
            except KeyError as e:
                yield e.args[0]

    g1 = guarded()
    next(g1)
    g2 = copied(g1)
    assert g2.throw(KeyError('thrown')) == 'thrown'
    assert next(g2) == 'waiting'
    g2.close()
    assert g2.gi_frame is None
    raises(StopIteration, next, g2)
    raises(StopIteration, next, copied(g2))

    print("Generator thrown into pickling OK!")

def test_pickle_generator_in_with():

    class Manager:
        def __init__(self, name, log):
            self.name = name
            self.log = log
        def __enter__(self):
            self.log.append('enter ' + self.name)
            return self
        def __exit__(self, *exc):
            self.log.append('exit %s %s' % (self.name, exc[0] and exc[0].__name__))
            return exc[0] is KeyError

    def work(log):
        with Manager('a', log) as a, Manager('b', log):
            got = yield a.name
            if got:
                raise got
        yield 'after'

    log = []
    g1 = work(log)
    assert next(g1) == 'a'

    s = pf.pickle_object([g1, log])
    g2, log2 = pf.unpickle_object(s)
    assert next(g2) == 'after'
    assert log2 == ['enter a', 'enter b', 'exit b None', 'exit a None']

    # The same state anew, left by an exception
    g2, log2 = pf.unpickle_object(s)
    assert g2.send(KeyError()) == 'after'
    assert log2 == ['enter a', 'enter b', 'exit b KeyError', 'exit a None']
    assert log == ['enter a', 'enter b']

    print("Generator in with pickling OK!")

def test_pickle_generator_in_loops():

    def walk(rows):
        for i, row in enumerate(rows):
            for key, value in row.items():
                for ch in value:
                    yield i, key, ch
            else:
                yield 'row end'

    rows = [{'a': 'xy', 'b': 'z'}, {'c': 'w'}]
    whole = list(walk(rows))
    for stop in range(len(whole) + 1):
        g1 = walk(rows)
        assert [next(g1) for _ in range(stop)] == whole[:stop]
        assert list(copied(g1)) == whole[stop:]

    print("Generator in loops pickling OK!")

def test_pickle_generator_delegation():

    def inner():
        got = yield 1
        got = yield got * 2
        return got

    def outer():
        first = yield from inner()
        second = yield from [first, 'b']
        return first, second

    g1 = outer()
    assert next(g1) == 1
    g2 = copied(g1)
    assert g2.gi_yieldfrom.__name__ == 'inner'
    assert g2.send(5) == 10
    g2 = copied(g2)
    assert g2.send('a') == 'a'
    g2 = copied(g2)
    assert next(g2) == 'b'
    assert raises(StopIteration, next, g2).value == ('a', None)

    print("Generator delegation pickling OK!")

def test_pickle_generator_expression():

    n = 3
    g1 = (x * y * n for x in range(3) if x for y in (1, 10))
    assert next(g1) == 3
    assert list(copied(g1)) == [30, 6, 60]

    print("Generator expression pickling OK!")

def test_pickle_coroutine():

    async def leaf(n):
        got = await Suspend('leaf %d' % n)
        return got + n

    async def root():
        total = 0
        for i in range(3):
            try:
                total += await leaf(i)
            finally:
                total += 100
        return total

    c1 = root()
    assert c1.send(None) == 'leaf 0'
    assert c1.send(1) == 'leaf 1'
    c2 = copied(c1)
    assert type(c2) is types.CoroutineType
    assert c2.cr_await.__name__ == 'leaf'
    assert c2.send(2) == 'leaf 2'
    assert finish(copied(c2), 3) == 1 + (2 + 1) + (3 + 2) + 300
    c1.close()
    c2.close()

    # Not started yet
    c1 = leaf(7)
    c2 = copied(c1)
    assert c2.send(None) == 'leaf 7'
    assert finish(c2, 1) == 8
    c1.close()

    print("Coroutine pickling OK!")

def test_pickle_async_with_and_for():

    class Lock:
        def __init__(self, log):
            self.log = log
        async def __aenter__(self):
            await Suspend('entering')
            self.log.append('in')
        async def __aexit__(self, *exc):
            await Suspend('leaving')
            self.log.append('out')

    async def numbers(n):
        for i in range(n):
            await Suspend('number')
            yield i

    async def work(log):
        async with Lock(log):
            async for i in numbers(2):
                log.append(i)
            log.append([i async for i in numbers(1)])
        return log

    whole = ['entering', 'number', 'number', 'number', 'leaving']
    for stop in range(len(whole) + 1):
        c1 = work([])
        assert [c1.send(None) for _ in range(stop)] == whole[:stop]
        c2 = copied(c1)
        assert [c2.send(None) for _ in range(stop, len(whole))] == whole[stop:]
        assert finish(c2) == ['in', 0, 1, [0], 'out']
        assert drain(c1) == whole[stop:]

    print("Async with and for pickling OK!")

def test_pickle_async_generator():

    async def agen():
        try:
            got = yield 1
            await Suspend('between')
            yield got
        finally:
            await Suspend('closing')

    a1 = agen()
    assert finish(a1.asend(None)) == 1
    a2 = copied(a1)
    step = a2.asend('sent')
    assert step.send(None) == 'between'
    # Within a step: the generator and the step that drives it
    a3, step3 = copied([a2, step])
    for gen, step in ((a3, step3), (a2, step)):
        assert finish(step) == 'sent'
        end = gen.aclose()
        assert end.send(None) == 'closing'
        assert finish(copied(end)) is None
        assert finish(end) is None

    # The first one is still where it was
    drain(a1.aclose())

    async def short():
        yield 'first'

    a1 = short()
    step = anext(a1, 'default')
    a2, step2 = copied([a1, step])
    assert finish(step2) == finish(step) == 'first'
    step = anext(a2, 'default')
    assert finish(copied(step)) == finish(step) == 'default'

    print("Async generator pickling OK!")

def test_pickle_match():

    class Point:
        __match_args__ = ('x', 'y')
        def __init__(self, x, y):
            self.x = x
            self.y = y

    def describe(obj):
        match obj:
            case Point(0, y):
                return 'on the axis at %d' % y
            case Point(x=x) if x > 100:
                return 'far'
            case [first, *rest]:
                return first, rest
            case {'kind': str(kind), **rest}:
                return kind, rest
            case 1 | 2 | None:
                return 'small'
            case _:
                return 'other'

    d2, p2 = copied([describe, Point])
    assert d2(p2(0, 5)) == 'on the axis at 5'
    assert d2(p2(101, 5)) == 'far'
    assert d2([1, 2, 3]) == (1, [2, 3])
    assert d2({'kind': 'a', 'b': 1}) == ('a', {'b': 1})
    assert d2(None) == 'small'
    assert d2(p2(1, 1)) == 'other'

    # Suspended in a guard's case
    def picker(items):
        for item in items:
            match item:
                case (a, b):
                    got = yield a
                    yield got, b
                case str() as text:
                    yield text

    g1 = picker([(1, 2), 'x'])
    next(g1)
    g2 = copied(g1)
    assert g2.send('got') == ('got', 2)
    assert next(g2) == 'x'

    print("Match pickling OK!")

def test_pickle_data_class():

    # What 'dataclasses' does, which does not ship: methods made for the fields of a class
    def record(cls):
        fields = tuple(cls.__annotations__)
        def __init__(self, *args, **kwargs):
            values = dict(zip(fields, args)) | kwargs
            for f in fields:
                setattr(self, f, values[f] if f in values else getattr(cls, f))
        def __eq__(self, other):
            return type(self) is type(other) and all(getattr(self, f) == getattr(other, f) for f in fields)
        def __repr__(self):
            return '%s(%s)' % (cls.__qualname__, ', '.join('%s=%r' % (f, getattr(self, f)) for f in fields))
        for func in (__init__, __eq__, __repr__):
            setattr(cls, func.__name__, func)
        cls.__match_args__ = fields
        return cls

    @record
    class Unit:
        name: str
        health: int = 100
        path: list = ()

    u1 = Unit('knight', path=[1])
    u2 = copied(u1)
    assert u2.path == [1] and u2.health == 100
    assert repr(u2) == repr(u1)
    cls = type(u2)
    assert cls is not Unit
    assert cls.__annotations__ == {'name': str, 'health': int, 'path': list}
    assert cls('knight', 100, [1]) == u2
    match u2:
        case cls(name, health):
            assert (name, health) == ('knight', 100)
        case _:
            raise Exception("The fields are lost to 'match'")

    print("Data class pickling OK!")

def test_pickle_annotations():

    # Not evaluated before the save: that is done by a function of the class
    class Node:
        next: Node
        size: int

    def link(a: Node, b: Missing = None) -> Node: pass

    n2, l2 = copied([Node, link])
    assert n2.__annotations__['next'] is n2
    assert n2.__annotations__['size'] is int
    raises(NameError, lambda: l2.__annotations__)

    print("Annotation pickling OK!")

def test_pickle_slots():

    class Base:
        __slots__ = ('a', 'b')

    class Derived(Base):
        __slots__ = ('c', '__weakref__')

    class Open(Derived):
        pass

    d1 = Derived()
    d1.a = [d1]
    d1.c = 'c'
    d2, ref = copied([d1, weakref.ref(d1)])
    assert d2.a[0] is d2
    assert d2.c == 'c'
    assert ref() is d2
    raises(AttributeError, getattr, d2, 'b')
    raises(AttributeError, setattr, d2, 'z', 1)

    o1 = Open()
    o1.b = 1
    o1.z = 2
    o2 = copied(o1)
    assert (o2.b, o2.z) == (1, 2)
    assert o2.__dict__ == {'z': 2}

    print("Slots pickling OK!")

def test_pickle_descriptors():

    class Checked:
        def __set_name__(self, owner, name):
            self.name = '_' + name
        def __get__(self, obj, objtype=None):
            return self if obj is None else getattr(obj, self.name)
        def __set__(self, obj, value):
            if value < 0:
                raise ValueError(value)
            setattr(obj, self.name, value)

    class Account:
        balance = Checked()
        @property
        def double(self):
            """ Twice the balance """
            return self.balance * 2
        @functools.cached_property
        def slow(self):
            self.calls = getattr(self, 'calls', 0) + 1
            return self.balance + 1

    a1 = Account()
    a1.balance = 5
    assert a1.slow == 6
    a2 = copied(a1)
    a2.balance = 7
    assert a2.double == 14
    assert a2.slow == 6 and a2.calls == 1
    assert type(a2).double.__doc__ == Account.double.__doc__
    raises(ValueError, setattr, a2, 'balance', -1)

    print("Property and descriptor pickling OK!")

def test_pickle_exception_details():

    try:
        try:
            {}['missing']
        except KeyError as e:
            e.add_note('a note')
            raise ValueError('outer', 1) from e
    except ValueError as e:
        e1 = e
    e1.extra = [e1]
    e2 = copied(e1)
    assert e2.args == ('outer', 1)
    assert type(e2.__cause__) is KeyError
    assert e2.__context__ is e2.__cause__
    assert e2.__cause__.__notes__ == ['a note']
    assert e2.extra[0] is e2
    assert e2.__suppress_context__
    assert e2.__traceback__.tb_lineno == e1.__traceback__.tb_lineno
    assert ''.join(traceback.format_exception(e1)) == ''.join(traceback.format_exception(e2))
    e1.extra = None

    e1 = raises(AttributeError, getattr, 'text', 'nothing')
    e2 = copied(e1)
    assert (e2.name, e2.obj) == ('nothing', 'text')

    e1 = raises(SyntaxError, compile, 'a b', 'file', 'exec')
    e2 = copied(e1)
    assert (e2.filename, e2.lineno, e2.text) == ('file', 1, e1.text)

    e1 = raises(UnicodeDecodeError, b'a\xff'.decode, 'utf-8')
    e2 = copied(e1)
    assert str(e1) == str(e2)
    assert (e2.start, e2.object) == (1, b'a\xff')

    print("Exception detail pickling OK!")

def test_pickle_exception_groups():

    e1 = ExceptionGroup('several', [ValueError(1), ExceptionGroup('nested', [KeyError('k'), TypeError()])])
    e2 = copied(e1)
    assert repr(e1) == repr(e2)
    match, rest = e2.split(KeyError)
    assert repr(match) == "ExceptionGroup('several', [ExceptionGroup('nested', [KeyError('k')])])"
    assert len(rest.exceptions) == 2
    assert type(copied(BaseExceptionGroup('b', [KeyboardInterrupt()]))) is BaseExceptionGroup

    # Suspended while a group is taken apart
    def handler():
        try:
            raise ExceptionGroup('g', [ValueError(1), KeyError(2)])
        except* ValueError as part:
            yield 'values', len(part.exceptions)
        except* KeyError as part:
            yield 'keys', part.exceptions[0].args
        yield 'end'

    g1 = handler()
    assert next(g1) == ('values', 1)
    g2 = copied(g1)
    assert next(g2) == ('keys', (2,))
    assert next(g2) == 'end'
    drain(g1), drain(g2)

    print("Exception group pickling OK!")

def test_pickle_functools():

    p1 = functools.partial(int, base=2)
    assert copied(p1)('101') == 5
    p1 = functools.partial(pow, functools.Placeholder, 2)
    assert copied(p1)(5) == 25

    @functools.lru_cache(maxsize=2)
    def square(n):
        calls.append(n)
        return n * n

    calls = []
    square(1), square(2), square(1)
    s2 = copied(square)
    assert s2.cache_info() == (1, 2, 2, 2)
    s2(1), s2(3), s2(2)
    # 2 was the oldest when 3 came, and is worked out anew
    assert s2.cache_info() == (2, 4, 2, 2)
    assert calls == [1, 2]

    @functools.singledispatch
    def kind(obj):
        return 'object'
    @kind.register(int)
    def _(obj):
        return 'int'

    k2 = copied(kind)
    assert (k2('a'), k2(1), k2(True)) == ('object', 'int', 'int')

    @functools.wraps(square)
    def wrapper(n):
        return square(n)

    w2 = copied(wrapper)
    assert w2.__name__ == 'square'
    assert w2.__wrapped__ is not wrapper.__wrapped__

    @functools.total_ordering
    class Rank:
        def __init__(self, n):
            self.n = n
        def __eq__(self, other):
            return self.n == other.n
        def __lt__(self, other):
            return self.n < other.n

    a, b = copied([Rank(1), Rank(2)])
    assert a <= b and b > a and max(a, b) is b

    keys = copied([functools.cmp_to_key(lambda x, y: y - x)])[0]
    assert sorted([1, 3, 2], key=keys) == [3, 2, 1]

    print("functools pickling OK!")

def test_pickle_itertools():

    # A maker of each, how far it is run before the save, and what is left then
    cases = [
        (lambda: itertools.accumulate([1, 2, 3, 4]), 2, [6, 10]),
        (lambda: itertools.accumulate([1, 2, 3], operator.mul, initial=5), 2, [10, 30]),
        (lambda: itertools.batched('abcde', 2), 1, [('c', 'd'), ('e',)]),
        (lambda: itertools.chain([1, 2], [3], (4, 5)), 1, [2, 3, 4, 5]),
        (lambda: itertools.chain.from_iterable(['ab', 'c']), 1, ['b', 'c']),
        (lambda: itertools.combinations('abc', 2), 1, [('a', 'c'), ('b', 'c')]),
        (lambda: itertools.combinations_with_replacement('ab', 2), 1, [('a', 'b'), ('b', 'b')]),
        (lambda: itertools.compress('abcd', [1, 0, 1, 1]), 1, ['c', 'd']),
        (lambda: itertools.dropwhile(lambda x: x < 2, [1, 2, 1, 0]), 1, [1, 0]),
        (lambda: itertools.filterfalse(lambda x: x % 2, range(6)), 1, [2, 4]),
        (lambda: itertools.islice(itertools.count(10, 5), 1, 9, 3), 1, [30, 45]),
        (lambda: itertools.islice(itertools.cycle('abc'), 6), 2, ['c', 'a', 'b', 'c']),
        (lambda: itertools.pairwise([1, 2, 3, 4]), 1, [(2, 3), (3, 4)]),
        (lambda: itertools.permutations([1, 2, 3], 2), 3, [(2, 3), (3, 1), (3, 2)]),
        (lambda: itertools.product('ab', [1, 2]), 1, [('a', 2), ('b', 1), ('b', 2)]),
        (lambda: itertools.repeat('x', 3), 1, ['x', 'x']),
        (lambda: itertools.starmap(pow, [(2, 3), (3, 2)]), 1, [9]),
        (lambda: itertools.takewhile(lambda x: x < 3, [1, 2, 3, 1]), 1, [2]),
        (lambda: itertools.zip_longest('abc', [1], fillvalue=0), 1, [('b', 0), ('c', 0)]),
        (lambda: map(operator.add, [1, 2, 3], [10, 20, 30]), 1, [22, 33]),
        (lambda: filter(None, [0, 1, 0, 2]), 1, [2]),
        (lambda: zip('abc', [1, 2, 3]), 1, [('b', 2), ('c', 3)]),
        (lambda: iter(range(5)), 2, [2, 3, 4]),
        (lambda: iter(range(1 << 70, (1 << 70) + 2)), 1, [(1 << 70) + 1]),
    ]
    for make, steps, left in cases:
        i1 = make()
        for _ in range(steps):
            next(i1)
        i2 = copied(i1)
        assert type(i1) is type(i2)
        assert list(i2) == left, (type(i1), left)
        assert list(i1) == left

    # The two of a tee share what one has read ahead
    a1, b1 = itertools.tee(iter([1, 2, 3, 4]))
    next(a1), next(a1)
    a2, b2 = copied([a1, b1])
    assert list(b2) == [1, 2, 3, 4]
    assert list(a2) == [3, 4]

    groups = itertools.groupby('aabbbc')
    key, group = next(groups)
    next(group)
    groups, group = copied([groups, group])
    assert list(group) == ['a']
    assert [(k, len(list(g))) for k, g in groups] == [('b', 3), ('c', 1)]

    print("itertools pickling OK!")

def test_pickle_deque():

    d1 = collections.deque(range(200), maxlen=150)
    d1.rotate(7)
    d1.append(d1)
    d2 = copied(d1)
    assert d2.maxlen == 150
    assert list(d2)[:-1] == list(d1)[:-1]
    assert d2[-1] is d2
    d1.clear()

    d1 = collections.deque('abc')
    i1, r1 = iter(d1), reversed(d1)
    next(i1), next(r1)
    d2, i2, r2 = copied([d1, i1, r1])
    assert list(i2) == ['b', 'c']
    assert list(r2) == ['b', 'a']
    i1 = iter(d1)
    d2, i2 = copied([d1, i1])
    d2.append('d')
    raises(RuntimeError, next, i2)

    print("deque pickling OK!")

def test_pickle_collections():

    d1 = collections.defaultdict(list, a=[1])
    d2 = copied(d1)
    d2['b'].append(2)
    assert d2 == {'a': [1], 'b': [2]}

    o1 = collections.OrderedDict([('a', 1), ('b', 2), ('c', 3)])
    o1.move_to_end('a')
    i1 = iter(o1)
    next(i1)
    o2, i2 = copied([o1, i1])
    assert list(o2.items()) == [('b', 2), ('c', 3), ('a', 1)]
    assert list(i2) == ['c', 'a']
    assert o2.popitem() == ('a', 1)

    c2 = copied(collections.Counter('hello'))
    assert c2.most_common(1) == [('l', 2)]
    assert c2['z'] == 0

    base = {'a': 1}
    m2, base2 = copied([collections.ChainMap({}, base), base])
    base2['b'] = 2
    assert m2['b'] == 2

    Point = collections.namedtuple('Point', ['x', 'y'], defaults=[0])
    p2 = copied(Point(3))
    assert (p2.x, p2.y) == (3, 0)
    assert p2._replace(y=1) == (3, 1)
    assert repr(p2) == 'Point(x=3, y=0)'

    print("collections pickling OK!")

def test_pickle_array():

    for code, values in [('b', [-1, 2]), ('H', [65535]), ('q', [-(1 << 62)]), ('d', [0.5, -1e300]), ('w', '\u043f\U0001f43b')]:
        a1 = array.array(code, values)
        a2 = copied(a1)
        assert a1 == a2
        assert (a1.typecode, a1.itemsize) == (a2.typecode, a2.itemsize)

    a1 = array.array('i', range(5))
    view = memoryview(a1)[1:4]
    i1 = iter(a1)
    next(i1)
    a2, v2, i2 = copied([a1, view, i1])
    v2[0] = 100
    assert a2[1] == 100
    assert (v2.format, v2.shape) == ('i', (3,))
    assert list(i2) == [100, 2, 3, 4]
    raises(BufferError, a2.append, 5)
    v2.release()
    a2.append(5)

    print("array pickling OK!")

def test_pickle_memoryview_kinds():

    data = bytearray(range(12))
    grid = memoryview(data).cast('B', (3, 4))
    back = memoryview(data)[::-2]
    d2, g2, b2, ro = copied([data, grid, back, memoryview(data).toreadonly()])
    d2[5] = 99
    assert g2[1, 1] == 99
    assert g2.tolist()[2] == [8, 9, 10, 11]
    assert b2.tolist() == [11, 9, 7, 99, 3, 1]
    raises(TypeError, operator.setitem, ro, 0, 1)

    released = memoryview(data)
    released.release()
    raises(ValueError, len, copied(released))

    # A class with a buffer of its own
    class Packet:
        def __init__(self):
            self.data = bytearray(b'header:body')
        def __buffer__(self, flags):
            return memoryview(self.data)[7:]

    p1 = Packet()
    p2, v2 = copied([p1, memoryview(p1)])
    p2.data[7] = ord('B')
    assert bytes(v2) == b'Body'

    print("memoryview kind pickling OK!")

def test_pickle_io():

    t1 = io.StringIO()
    print('first', 'second', sep='\n', file=t1)
    t1.seek(0)
    t1.readline()
    t2 = copied(t1)
    assert t2.readline() == 'second\n'
    assert t2.getvalue() == 'first\nsecond\n'

    b1 = io.BytesIO(b'0123456789')
    b1.seek(4)
    view = b1.getbuffer()
    b2, v2 = copied([b1, view])
    v2[4] = ord('X')
    assert b2.read(2) == b'X5'
    raises(BufferError, b2.truncate, 0)
    v2.release()
    b2.truncate(0)

    t1.close()
    raises(ValueError, copied(t1).read)

    class Log(io.TextIOBase):
        def __init__(self):
            self.lines = []
        def write(self, text):
            self.lines.append(text)

    l2 = copied(Log())
    print('text', file=l2)
    assert l2.lines == ['text', '\n']

    print("io pickling OK!")

def test_pickle_weakref_callbacks():

    class Target:
        def method(self):
            return 'called'

    def gone(ref):
        log.append('gone')

    log = []
    t1 = Target()
    state = [t1, weakref.ref(t1, gone), weakref.ref(t1), gone, log]
    state2 = copied(state)
    ref, log2 = state2[1], state2[4]
    assert ref() is state2[0]
    assert ref.__callback__ is state2[3]
    # The callback writes to the log it was loaded with
    del state2[0]
    gc.collect()
    assert ref() is None
    assert log2 == ['gone'] and log == []

    keys = [Target(), Target()]
    wkd = weakref.WeakKeyDictionary({keys[0]: 'a', keys[1]: 'b'})
    wvd = weakref.WeakValueDictionary(a=keys[0], b=keys[1])
    wset = weakref.WeakSet(keys)
    meth = weakref.WeakMethod(keys[0].method)
    keys2, wkd, wvd, wset, meth = copied([keys, wkd, wvd, wset, meth])
    assert wkd[keys2[1]] == 'b' and wvd['a'] is keys2[0] and len(wset) == 2
    assert meth()() == 'called'
    del keys2[0]
    gc.collect()
    assert list(wkd.values()) == ['b'] and list(wvd) == ['b'] and len(wset) == 1
    assert meth() is None

    print("Weakref callback pickling OK!")

def test_pickle_metaclass():

    class Registry(type):
        def __new__(mcls, name, bases, ns, **kwargs):
            cls = super().__new__(mcls, name, bases, ns)
            cls.kwargs = kwargs
            mcls.made.append(name)
            return cls
        def __init__(cls, name, bases, ns, **kwargs):
            super().__init__(name, bases, ns)
        def __len__(cls):
            return len(cls.made)
        def __call__(cls, *args):
            obj = super().__call__(*args)
            obj.by_meta = True
            return obj
        made = []

    class Base(metaclass=Registry, colour='red'):
        pass

    class Derived(Base):
        pass

    d2 = copied(Derived)
    meta = type(d2)
    # A load makes no class by calling the metaclass, which would register it twice
    assert meta.made == ['Base', 'Derived']
    assert len(d2) == 2
    assert d2.__mro__[1].kwargs == {'colour': 'red'}
    assert d2().by_meta
    assert d2.__mro__[1].__subclasses__() == [d2]
    meta('Third', (d2,), {})
    assert len(d2) == 3 and len(Derived) == 2

    print("Metaclass pickling OK!")

def test_pickle_class_hooks():

    class Plugin:
        found = []
        def __init_subclass__(cls, /, tag=None, **kwargs):
            super().__init_subclass__(**kwargs)
            cls.tag = tag
            Plugin.found.append(cls)
        def __class_getitem__(cls, item):
            return cls.__name__, item

    class One(Plugin, tag='one'):
        pass

    o2 = copied(One)
    p2 = o2.__base__
    assert p2.found == [o2]
    assert o2.tag == 'one'
    assert o2[5] == ('One', 5)

    class Two(p2, tag='two'):
        pass

    assert [c.tag for c in p2.found] == ['one', 'two']
    assert len(Plugin.found) == 1

    # Changed after it was made
    One.added = lambda self: 'added'
    One.__name__ = 'Renamed'
    o2 = copied(One)
    assert o2().added() == 'added' and o2.__name__ == 'Renamed'

    print("Class hook pickling OK!")

def test_pickle_abstract_class():

    class Shape(abc.ABC):
        @abc.abstractmethod
        def area(self): pass
        @property
        @abc.abstractmethod
        def name(self): pass

    class Square(Shape):
        name = 'square'
        def area(self):
            return 4

    class Alien:
        pass

    Shape.register(Alien)
    shape, square, alien = copied([Shape, Square, Alien])
    raises(TypeError, shape)
    assert square().area() == 4
    assert isinstance(square(), shape)
    assert issubclass(alien, shape) and not issubclass(int, shape)

    print("Abstract class pickling OK!")

def test_pickle_type_parameters():

    type Pair[A, B = int] = tuple[A, B]
    type Tree = list[Tree] | None

    def first[T: (int, str), *Rest, **P](x: T, *rest) -> T:
        return x

    pair, tree, func = copied([Pair, Tree, first])
    assert pair.__name__ == 'Pair'
    a, b = pair.__type_params__
    assert pair.__value__.__args__ == (a, b)
    assert b.__default__ is int
    assert tree.__value__.__args__[0].__args__[0] is tree
    t, rest, p = func.__type_params__
    assert t.__constraints__ == (int, str)
    assert func.__annotations__['x'] is t
    assert p.args.__origin__ is p
    assert func(5) == 5

    a2 = copied(dict[str, list[int]])
    assert a2 == dict[str, list[int]]
    assert copied(int | str) == int | str

    print("Type parameter pickling OK!")

def test_pickle_shared_closures():

    def counter():
        count = 0
        def up():
            nonlocal count
            count += 1
            return count
        def read():
            return count
        return up, read

    up, read = counter()
    up()
    up2, read2 = copied([up, read])
    assert up2.__closure__[0] is read2.__closure__[0]
    up2(), up2()
    assert (read2(), read()) == (3, 1)

    # A cell shared by a generator that is under way and a function
    def shared():
        level = 1
        def set_level(n):
            nonlocal level
            level = n
        def run():
            while True:
                yield level
        return set_level, run()

    set_level, run = shared()
    assert next(run) == 1
    set2, run2 = copied([set_level, run])
    set2(7)
    assert (next(run2), next(run)) == (7, 1)

    # A function that knows itself, and a cell that is still empty
    def outer():
        def fact(n):
            return n * fact(n - 1) if n > 1 else 1
        def later():
            return unset
        if not fact:
            unset = 1
        return fact, later

    fact, later = copied(outer())
    assert fact(5) == 120
    raises(NameError, later)

    print("Shared closure pickling OK!")

def test_pickle_function_details():

    def func(a, b=[], /, c=3, *args, d, e=5, **kwargs):
        """ Its docstring """
        return a, b, c, args, d, e, kwargs

    func.attr = func
    f2 = copied(func)
    assert f2.attr is f2
    assert f2.__doc__ == func.__doc__
    assert f2.__kwdefaults__ == {'e': 5}
    assert f2(1, d=4, z=6) == (1, [], 3, (), 4, 5, {'z': 6})
    assert f2.__qualname__ == func.__qualname__

    class Host:
        def method(self):
            return self

    h2, bound = copied([(h1 := Host()), h1.method])
    assert bound() is h2
    assert bound == h2.method

    print("Function detail pickling OK!")

def test_pickle_cycles():

    class Node:
        pass

    a, b = Node(), Node()
    a.next, b.next = b, a
    a.items = {b: [a], 'pair': (a, b)}
    a.group = {a, b}
    a.frozen = frozenset([a])
    a.method = a.__init__
    a.cls = Node
    Node.instances = [a, b]
    a2 = copied(a)
    b2 = a2.next
    assert b2.next is a2
    assert a2.items[b2][0] is a2
    assert a2.items['pair'][1] is b2
    assert a2.group == {a2, b2}
    assert a2 in a2.frozen
    assert a2.cls is type(a2) is type(b2)
    assert a2.cls.instances[0] is a2

    # A tuple, a function and a class that hold one another
    def func():
        return holder
    holder = (func, [func])
    f2 = copied(func)
    assert f2()[0] is f2 and f2()[1][0] is f2

    # The hash of a member that is not complete before the set it is in
    class Named:
        def __init__(self, name):
            self.name = name
            self.peers = set()
        def __hash__(self):
            return hash(self.name)
        def __eq__(self, other):
            return self.name == other.name

    n1, n2 = Named('a'), Named('b')
    n1.peers |= {n1, n2}
    n2.peers |= {n1, n2}
    m1 = copied(n1)
    assert Named('b') in m1.peers and m1 in m1.peers
    assert len(m1.peers) == 2

    print("Cycle pickling OK!")

def test_pickle_deep_nesting():

    l1 = []
    for _ in range(100000):
        l1 = [l1]
    l2 = copied(l1)
    depth = 0
    while l2:
        l2 = l2[0]
        depth += 1
    assert depth == 100000

    print("Deep nesting pickling OK!")

def test_pickle_templates():

    name = 'world'
    t1 = t'hello {name!r:>10} and {1 + 1}'
    t2 = copied(t1)
    assert t2.strings == ('hello ', ' and ', '')
    i2 = t2.interpolations[0]
    assert (i2.value, i2.expression, i2.conversion, i2.format_spec) == ('world', 'name', 'r', '>10')
    assert t2.values == ('world', 2)

    print("Template string pickling OK!")

def test_pickle_namespaces():

    n1 = types.SimpleNamespace(a=1)
    n1.me = n1
    n2 = copied(n1)
    assert n2.a == 1 and n2.me is n2

    m1 = types.ModuleType('made_here', 'its docstring')
    exec('x = 1\ndef get(): return x', m1.__dict__)
    m2 = copied(m1)
    m2.x = 2
    assert m2.get() == 2 and m1.get() == 1
    assert m2.__name__ == 'made_here'

    # Those of C are there by their names
    for m in (sys, operator, itertools, array):
        assert copied(m) is m

    MISSING = sentinel('MISSING')
    l2 = copied([MISSING, MISSING])
    assert l2[0] is l2[1] and repr(l2[0]) == 'MISSING'

    print("Namespace pickling OK!")

def test_pickle_refusals():

    # What can't be loaded is an error that a script can catch
    raises(ValueError, pf.unpickle_object, b'')
    s = pf.pickle_object([1, 'text', (2, 3)])
    raises(Exception, pf.unpickle_object, s[:len(s) // 2])

    print("Refusal pickling OK!")


def run_tests():

    passed, failed = 0, []
    tests = [func for name, func in globals().items() if name.startswith('test_pickle_')]
    for test in tests:
        try:
            test()
            passed += 1
        except Exception:
            traceback.print_exc()
            print("%s FAILED!" % test.__name__)
            failed.append(test.__name__)

    print("%d passed, %d failed%s" % (passed, len(failed), ''.join('\n    ' + name for name in failed)))
    return not failed

try:
    success = run_tests()
except BaseException:
    success = False
    raise
finally:
    pf.set_exit_status(0 if success else 1)
    pf.global_event(pf.SDL_QUIT, None)
