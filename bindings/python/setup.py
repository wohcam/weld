from setuptools import Distribution, setup
from setuptools.command.bdist_wheel import bdist_wheel


class PlatformDistribution(Distribution):
    """Wheels carry the shared library, so each is for one platform."""

    def has_ext_modules(self):
        return True


class AnyPython3(bdist_wheel):
    """ctypes loads the library, so a wheel fits every Python 3."""

    def get_tag(self):
        return "py3", "none", super().get_tag()[2]


setup(distclass=PlatformDistribution, cmdclass={"bdist_wheel": AnyPython3})
