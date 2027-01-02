package runner

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
)

// Run executes the external compiler infrastructure pipeline.
// It synchronizes physical resource locations and manages stream lifetimes.
func Run(cCode string) error {
	cwd, err := os.Getwd()
	if err != nil {
		return fmt.Errorf("failed to retrieve current working directory: %w", err)
	}

	gcDir := filepath.Join(cwd, "foxgc")
	outDir := filepath.Join(cwd, "out")
	genFileName := filepath.Join(outDir, "main_gen.c")
	outputExecutablePath := filepath.Join(outDir, "output")

	if err := os.MkdirAll(outDir, 0755); err != nil {
		return fmt.Errorf("failed to create output directory: %w", err)
	}

	// Emit the program payload onto the persistent storage layer
	if err := os.WriteFile(genFileName, []byte(cCode), 0644); err != nil {
		return fmt.Errorf("failed to physically write generated C code: %w", err)
	}

	tccPath := filepath.Join(cwd, "deps", "tinycc", "tcc")
	libPath := filepath.Join(cwd, "deps", "tinycc")

	gcSources := []string{
		filepath.Join(gcDir, "heap.c"),
		filepath.Join(gcDir, "mark.c"),
		filepath.Join(gcDir, "sweep.c"),
		filepath.Join(gcDir, "collect.c"),
	}

	args := []string{
		"-B" + libPath,
		"-I" + gcDir,
		"-o", outputExecutablePath,
		genFileName,
	}
	args = append(args, gcSources...)

	// Bind the compilation phase to specific structural paths, avoiding stdin duplication
	cmd := exec.Command(tccPath, args...)
	cmd.Env = append(os.Environ(), "TCC_LIB_PATH="+libPath)

	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr

	// Invoke the backend compiler binary descriptor directly
	if err := cmd.Start(); err != nil {
		return fmt.Errorf("failed to start TCC process: %w", err)
	}

	if err := cmd.Wait(); err != nil {
		return fmt.Errorf("execution finished with error: %w", err)
	}

	return nil
}
