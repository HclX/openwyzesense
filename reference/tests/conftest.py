# The hardware bench for the tests that ask for one (docs/lab.md): a test names the roles it needs,
#
#     @pytest.mark.lab_roles('gateway+local-host-link', 'controllable-sensor', tx=True)
#     def test_something(bench):
#         bench['controllable-sensor'].device ...
#
# and is skipped unless OWS_HW=1 (and OWS_HW_TX=1 with tx=True), or when this bench's lab.toml cannot fill them.
import os

import owslab
import pytest


def pytest_configure(config):
    config.addinivalue_line(
        'markers', 'lab_roles(*roles, tx=False): the bench roles a hardware test needs (docs/lab.md)'
    )


@pytest.fixture(scope='session')
def lab():
    try:
        return owslab.load()
    except owslab.LabError as e:
        pytest.fail(str(e))


@pytest.fixture
def bench(request, lab):
    marker = request.node.get_closest_marker('lab_roles')
    if marker is None:
        pytest.fail('the bench fixture needs @pytest.mark.lab_roles(...)')
    if os.environ.get('OWS_HW') != '1':
        pytest.skip('hardware test: set OWS_HW=1')
    if marker.kwargs.get('tx') and os.environ.get('OWS_HW_TX') != '1':
        pytest.skip("transmits: set OWS_HW_TX=1 (with the user's permission)")
    try:
        topo = lab.resolve(*marker.args)
    except owslab.Unsatisfiable as e:
        pytest.skip(str(e))
    for _, assigned in topo:
        _, problem = owslab.locate(assigned.device)
        if problem:
            pytest.fail(f'{assigned.device.name}: {problem}')
    return topo
