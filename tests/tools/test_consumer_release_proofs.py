"""Release exemptions require independent complete-source or member identity."""
import hashlib
import pathlib
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / 'tools'))
import check_release_artifact as artifact
import release_dependency_proofs as proofs


def digest(data):
    return hashlib.sha256(data).hexdigest()


class ReleaseProofContract(unittest.TestCase):
    def setUp(self):
        self.payload = b'Independent release provenance has a precise upstream identity.'
        self.blob = b'MZ' + bytes(126) + self.payload + bytes(48)
        self.constants = dict(tables=[], padding_pairs=[])
        self.entry = dict(id='fixture.dll', binary='fixture.dll', bytes=len(self.blob),
            sha256=digest(self.blob), license=['MIT'], archive=dict(
                url='https://example.invalid/release.tar', sha256='a'*64,
                member='bin/fixture.dll', member_sha256=digest(self.blob)))

    def regions(self, blob, entries=None):
        catalogs = self.constants, dict(distribution_binaries=entries if entries is not None else [self.entry])
        with patch.object(proofs, 'read_catalogs', return_value=catalogs):
            return proofs.dependency_source_ranges(blob)

    def classify(self, blob, regions, data=None):
        data = self.payload if data is None else data
        parts = [dict(name='authored-input', data=data, code=bytearray(len(data)), sha1='fixture')]
        fingerprints = {hash(data[index:index+artifact.WINDOW])
                        for index in range(len(data)-artifact.WINDOW+1)}
        return artifact.classify_binary(blob, parts, None, fingerprints, regions)[0]

    def test_unrecorded_hash_has_no_distribution_exemption(self):
        entry = dict(self.entry, sha256='b'*64,
                     archive=dict(self.entry['archive'], member_sha256='b'*64))
        regions = self.regions(self.blob, [entry])
        self.assertEqual(regions, [])
        self.assertGreater(self.classify(self.blob, regions)['data_bytes_found'], 0)

    def test_non_upstream_match_outside_complete_table_fails(self):
        table = self.payload[:32]
        self.constants['tables'] = [dict(id='authored-table', bytes=len(table),
            prefix_hex=table[:16].hex(), sha256=digest(table),
            source=dict(url='https://example.invalid/table.c', license='MIT'))]
        outside = b'An unrelated original-image occurrence remains unexplained.'
        blob = self.blob + outside
        regions = self.regions(blob, [])
        self.assertEqual(len(regions), 1)
        self.assertEqual(regions[0]['bytes'], len(table))
        report = self.classify(blob, regions, table + outside)
        self.assertGreater(report['data_bytes_found'], 0)
        self.assertTrue(report['binary_occurrences'])
        self.assertTrue(report['accepted_by_class'])

    def test_one_changed_byte_voids_complete_member_identity(self):
        self.assertEqual(self.classify(self.blob, self.regions(self.blob))['data_bytes_found'], 0)
        changed = bytearray(self.blob)
        changed[-1] ^= 1  # Outside the matching payload: that copy still needs proof.
        regions = self.regions(bytes(changed))
        self.assertEqual(regions, [])
        self.assertGreater(self.classify(bytes(changed), regions)['data_bytes_found'], 0)

    def test_accepted_runs_report_class_input_offsets_and_evidence(self):
        regions = self.regions(self.blob)
        report = self.classify(self.blob, regions)
        self.assertEqual(report['data_bytes_found'], 0)
        self.assertGreater(report['accepted_by_class']['upstream distribution binary'], 0)
        accepted = report['accepted_occurrences']
        self.assertTrue(accepted)
        self.assertTrue(all(row['classification'] == 'upstream distribution binary' for row in accepted))
        self.assertEqual(accepted[0]['input_offset'], 0)
        self.assertEqual(accepted[0]['binary_offset'], 128)
        self.assertEqual(accepted[0]['proof_id'], 'upstream-binary:fixture.dll')
        self.assertEqual(accepted[0]['proof_bytes'], len(self.blob))
        self.assertEqual(regions[0]['archive'], self.entry['archive'])

    def test_unmatched_catalog_entry_is_reported_unused(self):
        catalogs = self.constants, dict(distribution_binaries=[self.entry])
        self.assertEqual(proofs.unused_proof_entries(self.regions(self.blob), catalogs), [])
        unused = proofs.unused_proof_entries([], catalogs)
        self.assertEqual([entry['proof_id'] for entry in unused], ['upstream-binary:fixture.dll'])
        self.assertEqual(unused[0]['archive']['sha256'], 'a'*64)

    def test_named_hex_zero_adjacency_is_bounded_and_requires_complete_digits(self):
        data = b'0123456789abcdef\0'
        arrays = [dict(values=list(data), source='authored.c', source_line=1,
            literal='hex_lowercase', encoding='UTF-8', element_bytes=1, signed=False)]
        prefix = b'MZ'+bytes(126)
        blob = prefix + bytes(9) + data + bytes(9) + b'outside'
        regions = artifact.independent_source_ranges(blob, arrays)
        region = next(row for row in regions if row['proof_id'] == 'hex-zero:hex_lowercase')
        self.assertEqual(region['offset'], len(prefix)+2)
        self.assertEqual(region['bytes'], len(data)+14)
        self.assertEqual((region['zero_prefix'], region['zero_suffix']), (7, 7))
        partial = prefix+bytes(9)+data[:-2]+b'X\0'+bytes(9)
        self.assertFalse(any(row['proof_id'] == 'hex-zero:hex_lowercase'
                             for row in artifact.independent_source_ranges(partial, arrays)))
        nonzero = prefix+b'X'+data+b'Y'
        region = next(row for row in artifact.independent_source_ranges(nonzero, arrays)
                      if row['proof_id'] == 'hex-zero:hex_lowercase')
        self.assertEqual((region['zero_prefix'], region['zero_suffix']), (0, 0))


if __name__ == '__main__':
    unittest.main()
