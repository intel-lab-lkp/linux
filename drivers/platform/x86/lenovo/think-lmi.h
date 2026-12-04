/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef _THINK_LMI_H_
#define _THINK_LMI_H_

#include <linux/types.h>
#include <linux/wmi.h>

#define TLMI_SETTINGS_COUNT  256
#define TLMI_SETTINGS_MAXLEN 512
#define TLMI_PWD_BUFSIZE     129
#define TLMI_LANG_MAXLEN       4
#define TLMI_INDEX_MAX        32

#define TLMI_ATTRIBUTE_GUID "4B79FBA6-FFD4-41B6-8EA8-E81CDA0F5FC3"
#define TLMI_AUTHENTICATION_GUID "5cb5f556-30ce-40d3-a135-7ca0648a5a52"
#define TLMI_AUTHENTICATION_DATA_GUID "1178acfd-78a1-46d8-a8eb-5f7cb74a3b4e"
#define TLMI_PLATFORM_GUID "FC1678AB-DD14-432A-BBFA-621DF8D5AE51"
#define TLMI_FUNCTION_GUID "B8FD1C30-EEC5-4037-87D2-CF513A92BB23"

/* Possible error values */
struct tlmi_err_codes {
	const char *err_str;
	int err_code;
};

enum encoding_option {
	TLMI_ENCODING_ASCII,
	TLMI_ENCODING_SCANCODE,
};

enum level_option {
	TLMI_LEVEL_USER,
	TLMI_LEVEL_MASTER,
};

/*
 * There are a limit on the number of WMI operations you can do if you use
 * the default implementation of saving on every set. This is due to a
 * limitation in EFI variable space used.
 * Have a 'bulk save' mode where you can manually trigger the save, and can
 * therefore set unlimited variables - for users that need it.
 */
enum save_mode {
	TLMI_SAVE_SINGLE,
	TLMI_SAVE_BULK,
	TLMI_SAVE_SAVE,
};

/* GUIDs can differ between platforms */
struct tlmi_cert_guids {
	const char *thumbprint;
	const char *set_bios_setting;
	const char *save_bios_setting;
	const char *cert_to_password;
	const char *clear_bios_cert;
	const char *update_bios_cert;
	const char *set_bios_cert;
};

/* password configuration details */
#define TLMI_PWDCFG_MODE_LEGACY    0
#define TLMI_PWDCFG_MODE_PASSWORD  1
#define TLMI_PWDCFG_MODE_MULTICERT 3

struct tlmi_pwdcfg_core {
	uint32_t password_mode;
	uint32_t password_state;
	uint32_t min_length;
	uint32_t max_length;
	uint32_t supported_encodings;
	uint32_t supported_keyboard;
};

struct tlmi_pwdcfg_ext {
	uint32_t hdd_user_password;
	uint32_t hdd_master_password;
	uint32_t nvme_user_password;
	uint32_t nvme_master_password;
};

/* fields specific to tlmi-authdata driver */
struct tlmi_pwdcfg_authdata {
	bool strong_password;
	bool deploy_mode;
	bool sys_mgr_pwd_ctrl;
	bool power_on_pwd_ctrl;
	bool storage_pwd_ctrl;
	bool sys_mgr_setup_ctrl;
};

struct tlmi_pwdcfg {
	struct tlmi_pwdcfg_core core;
	struct tlmi_pwdcfg_ext ext;
	struct tlmi_pwdcfg_authdata authdata;
};

/* password setting details */
struct tlmi_pwd_setting {
	struct kobject kobj;
	struct wmi_device *wdev;
	bool pwd_enabled;
	char password[TLMI_PWD_BUFSIZE];
	const char *pwd_type;
	const char *role;
	int minlen;
	int maxlen;
	enum encoding_option encoding;
	char kbdlang[TLMI_LANG_MAXLEN];
	int index; /*Used for HDD and NVME auth */
	enum level_option level;
	bool cert_installed;
	char *signature;
	char *save_signature;
};

/* Attribute setting details */
struct tlmi_attr_setting {
	struct kobject kobj;
	struct wmi_device *wdev;
	struct list_head node;
	int index;
	char *name;
	char *display_name;
	char *possible_values;
	char *current_value;
	char *factory_default;
	unsigned char access_level;
	bool read_only;
};

/* Platform setting details */
struct tlmi_platform_setting {
	struct kobject kobj;
	struct wmi_device *wdev;
	int index;
	char *name;
	char *display_name;
	char *possible_values;
	char *current_value;
	bool on_reboot;
	struct list_head node;
};

/* Function setting details */
struct tlmi_function_setting {
	struct kobject kobj;
	struct wmi_device *wdev;
	int index;
	char *name;
	char *possible_values;
	char *current_value;
	struct list_head node;
};

struct think_lmi {
	struct wmi_device *wmi_device;

	bool can_set_bios_settings;
	bool can_get_bios_selections;
	bool can_set_bios_password;
	bool can_get_password_settings;
	bool pending_changes;
	bool can_debug_cmd;
	bool opcode_support;
	bool certificate_support;
	enum save_mode save_mode;
	bool save_required;
	bool reboot_required;
	bool thinkcenter_mode;
	bool platform_settings_support;
	bool function_settings_support;

	struct list_head settings;
	struct list_head platform_settings;
	struct list_head function_settings;
	struct device *class_dev;
	struct kset *attribute_kset;
	struct kset *authentication_kset;
	struct wmi_device *config_wdev;
	struct wmi_device *auth_wdev;

	struct tlmi_pwdcfg pwdcfg;
	struct tlmi_pwd_setting *pwd_admin;
	struct tlmi_pwd_setting *pwd_power;
	struct tlmi_pwd_setting *pwd_system;
	struct tlmi_pwd_setting *pwd_hdd;
	struct tlmi_pwd_setting *pwd_nvme;
	struct mutex tlmi_auth_lock; /* shared between auth and config */

	const struct tlmi_cert_guids *cert_guid;
};

/* Used by tlmi to sync the different sub-drivers */
struct component_match;
void tlmi_attr_match_add(struct device *master, struct component_match **matchptr);
void tlmi_attr_release_setting(struct tlmi_attr_setting *setting);
void tlmi_authdata_match_add(struct device *master, struct component_match **matchptr);
void tlmi_auth_match_add(struct device *master, struct component_match **matchptr);
void tlmi_platform_match_add(struct device *master, struct component_match **matchptr);
void tlmi_platform_release_setting(struct tlmi_platform_setting *setting);
void tlmi_function_match_add(struct device *master, struct component_match **matchptr);
void tlmi_function_release_setting(struct tlmi_function_setting *setting);
int tlmi_auth_authenticate_user(struct think_lmi *td);

#endif /* !_THINK_LMI_H_ */
