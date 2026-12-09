.. SPDX-License-Identifier: GFDL-1.1-no-invariants-or-later

.. _frontend-property-satellite-systems:

*********************************************
Properties used on satellite delivery systems
*********************************************


.. _dvbs-params:

DVB-S delivery system
=====================

The following parameters are valid for DVB-S:

-  :ref:`DTV_API_VERSION <DTV-API-VERSION>`

-  :ref:`DTV_DELIVERY_SYSTEM <DTV-DELIVERY-SYSTEM>`

-  :ref:`DTV_TUNE <DTV-TUNE>`

-  :ref:`DTV_CLEAR <DTV-CLEAR>`

-  :ref:`DTV_FREQUENCY <DTV-FREQUENCY>`

-  :ref:`DTV_INVERSION <DTV-INVERSION>`

-  :ref:`DTV_SYMBOL_RATE <DTV-SYMBOL-RATE>`

-  :ref:`DTV_INNER_FEC <DTV-INNER-FEC>`

-  :ref:`DTV_VOLTAGE <DTV-VOLTAGE>`

-  :ref:`DTV_TONE <DTV-TONE>`

In addition, the :ref:`DTV QoS statistics <frontend-stat-properties>`
are also valid.

Future implementations might add those two missing parameters:

-  :ref:`DTV_DISEQC_MASTER <DTV-DISEQC-MASTER>`

-  :ref:`DTV_DISEQC_SLAVE_REPLY <DTV-DISEQC-SLAVE-REPLY>`


.. _dvbs2-params:

DVB-S2 delivery system
======================

In addition to all parameters valid for DVB-S, DVB-S2 supports the
following parameters:

-  :ref:`DTV_MODULATION <DTV-MODULATION>`

-  :ref:`DTV_PILOT <DTV-PILOT>`

-  :ref:`DTV_ROLLOFF <DTV-ROLLOFF>`

-  :ref:`DTV_STREAM_ID <DTV-STREAM-ID>`

-  :ref:`DTV_SCRAMBLING_SEQUENCE_INDEX <DTV-SCRAMBLING-SEQUENCE-INDEX>`

In addition, the :ref:`DTV QoS statistics <frontend-stat-properties>`
are also valid.


.. _turbo-params:

Turbo code delivery system
==========================

In addition to all parameters valid for DVB-S, turbo code supports the
following parameters:

-  :ref:`DTV_MODULATION <DTV-MODULATION>`


.. _isdbs-params:

ISDB-S delivery system
======================

The following parameters are valid for ISDB-S:

-  :ref:`DTV_API_VERSION <DTV-API-VERSION>`

-  :ref:`DTV_DELIVERY_SYSTEM <DTV-DELIVERY-SYSTEM>`

-  :ref:`DTV_TUNE <DTV-TUNE>`

-  :ref:`DTV_CLEAR <DTV-CLEAR>`

-  :ref:`DTV_FREQUENCY <DTV-FREQUENCY>`

-  :ref:`DTV_INVERSION <DTV-INVERSION>`

-  :ref:`DTV_SYMBOL_RATE <DTV-SYMBOL-RATE>`

-  :ref:`DTV_INNER_FEC <DTV-INNER-FEC>`

-  :ref:`DTV_VOLTAGE <DTV-VOLTAGE>`

-  :ref:`DTV_STREAM_ID <DTV-STREAM-ID>`


.. _isdbs3-params:

ISDB-S3 delivery system
=======================

ISDB-S3 is defined in ARIB STD-B44 and Rec. ITU-R BO.2098. It is a
different system from ISDB-S: the frame structure, the TMCC and the
inner code (LDPC) differ.

The following parameters are valid for ISDB-S3:

-  :ref:`DTV_API_VERSION <DTV-API-VERSION>`

-  :ref:`DTV_DELIVERY_SYSTEM <DTV-DELIVERY-SYSTEM>`

-  :ref:`DTV_TUNE <DTV-TUNE>`

-  :ref:`DTV_CLEAR <DTV-CLEAR>`

-  :ref:`DTV_FREQUENCY <DTV-FREQUENCY>`

-  :ref:`DTV_INVERSION <DTV-INVERSION>`

-  :ref:`DTV_SYMBOL_RATE <DTV-SYMBOL-RATE>`

-  :ref:`DTV_VOLTAGE <DTV-VOLTAGE>`

-  :ref:`DTV_STREAM_ID <DTV-STREAM-ID>`

The following parameters are only reported:

-  :ref:`DTV_MODULATION <DTV-MODULATION>`

-  :ref:`DTV_INNER_FEC <DTV-INNER-FEC>`

-  :ref:`DTV_ROLLOFF <DTV-ROLLOFF>`

-  :ref:`DTV_STREAM_TYPE <DTV-STREAM-TYPE>`

In addition, the :ref:`DTV QoS statistics <frontend-stat-properties>`
are also valid.

.. note::

  #. Applications should always set :ref:`DTV_SYMBOL_RATE <DTV-SYMBOL-RATE>`.
     After :ref:`DTV_CLEAR <DTV-CLEAR>` with ISDB-S3 selected, the
     default is 33,756,100 symbols/second, the example rate of ARIB
     STD-B44.

  #. The roll-off factor is always 0.03 (``ROLLOFF_3``).

  #. A carrier holds up to 16 streams. :ref:`DTV_STREAM_ID <DTV-STREAM-ID>`
     selects the stream to output by its 16-bit transmission stream ID,
     and it must be set. A value above 65535, including
     ``NO_STREAM_ID_FILTER``, is rejected.

  #. The modulation and the code rate of each slot are signalled in the
     TMCC, and the receiver takes them from there. While the frontend
     is locked, :ref:`DTV_MODULATION <DTV-MODULATION>` and
     :ref:`DTV_INNER_FEC <DTV-INNER-FEC>` report the transmission mode
     that carries most of the slots of the selected stream. Otherwise,
     they report ``QAM_AUTO`` and ``FEC_AUTO``. The ISDB layer
     properties are not used.
